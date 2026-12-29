/*
 * sraw_metal_ui.mm — Apple Metal GPU Compute Demosaicing + Highlight Recovery + S-Log3/Rec.709 + 3D LUT Pipeline
 * and Native macOS Cocoa "Source Settings..." Modal Panel (with 60 FPS Live Metal Preview, RGB/Luma Waveform Scope,
 * Frame Scrubber, and .cube 3D LUT Loader) for Sony 12-bit .SRAW in Adobe Premiere Pro.
 */

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "sraw_metal_ui.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <malloc/malloc.h>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

// Portable IEEE-754 float32 -> float16 (binary16) converter for MTLPixelFormatRGBA16Float 3D LUT upload
static inline uint16_t float32_to_fp16_bits(float f) {
    uint32_t x = 0;
    std::memcpy(&x, &f, sizeof(x));
    uint32_t sign = (x >> 16) & 0x8000U;
    int32_t  exp  = static_cast<int32_t>((x >> 23) & 0xFFU) - 127 + 15;
    uint32_t mant = x & 0x007FFFFFU;

    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant = (mant | 0x00800000U) >> (1 - exp);
        return static_cast<uint16_t>(sign | ((mant + 0x00001000U) >> 13));
    }
    if (exp >= 31) {
        if (exp == 143 && mant != 0U) {
            return static_cast<uint16_t>(sign | 0x7E00U); // NaN
        }
        return static_cast<uint16_t>(sign | 0x7C00U); // Inf / clamp
    }
    uint32_t rounded = mant + 0x00001000U;
    if (rounded & 0x00800000U) {
        rounded = 0U;
        if (++exp >= 31) return static_cast<uint16_t>(sign | 0x7C00U);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (rounded >> 13));
}

struct SrawGpuParams {
    uint32_t src_stride;
    uint32_t act_w;
    uint32_t act_h;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t dst_stride_px;
    uint32_t color_mode; // 0 = Rec709 soft, 1 = S-Log3 / S-Gamut3.Cine, 2 = Linear Rec709
    uint32_t flags;      // bit0 = is_float32, bit1 = bottom_up, bit2 = full_res, bit3 = lut_active
    float    black_level;
    float    inv_range;
    float    rg;
    float    gg;
    float    bg;
    float    exp_gain;
    float    hl_rec;
    float    lut_mix;
    float    m00, m01, m02, lut_scale;
    float    m10, m11, m12, lut_bias;
    float    m20, m21, m22, contrast;
    float    lut_dmin0, lut_dmin1, lut_dmin2, saturation;
    float    lut_dinv0, lut_dinv1, lut_dinv2, lut_dpad1;
};

struct SrawUnpackParams {
    uint32_t width;
    uint32_t height;
    uint32_t rows_half;
    uint32_t cols_tile;
    uint32_t payload_len;
    uint32_t raw_fmt;
};

static const char *kMetalShaderSrc = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct SrawGpuParams {
    uint  src_stride;
    uint  act_w;
    uint  act_h;
    uint  dst_w;
    uint  dst_h;
    uint  dst_stride_px;
    uint  color_mode;
    uint  flags;
    float black_level;
    float inv_range;
    float rg;
    float gg;
    float bg;
    float exp_gain;
    float hl_rec;
    float lut_mix;
    float m00, m01, m02, lut_scale;
    float m10, m11, m12, lut_bias;
    float m20, m21, m22, contrast;
    float lut_dmin0, lut_dmin1, lut_dmin2, saturation;
    float lut_dinv0, lut_dinv1, lut_dinv2, lut_dpad1;
};

inline int reflect_coord(int c, int lim) {
    if (c < 0) return -c;
    if (c >= lim) return 2 * lim - 2 - c;
    return c;
}

inline float sample_bayer(device const ushort *bayer, int x, int y, constant SrawGpuParams &p) {
    int cx = reflect_coord(x, int(p.act_w));
    int cy = reflect_coord(y, int(p.act_h));
    return (float(bayer[uint(cy) * p.src_stride + uint(cx)]) - p.black_level) * p.inv_range;
}

inline float linear_to_slog3(float x) {
    if (x >= 0.01125000f) {
        return (420.0f + log10((x + 0.01f) / (0.18f + 0.01f)) * 261.5f) / 1023.0f;
    }
    return (x * (171.2102946929f - 95.0f) / 0.01125000f + 95.0f) / 1023.0f;
}

inline float linear_to_scinetone(float x) {
    if (x <= 0.0f) return 0.0f;
    float compressed = (x * (1.0f + 0.14f * x)) / (1.0f + 0.86f * x);
    float g = (compressed < 0.0180539685f) ? (4.5f * compressed)
                                           : (1.0992968268f * pow(compressed, 0.45f) - 0.0992968268f);
    if (g <= 1.0f) {
        return g * g * (3.0f - 2.0f * g) * 0.20f + g * 0.80f;
    }
    return g;
}

inline float linear_to_rec709_soft(float x) {
    if (x <= 0.0f) return 0.0f;
    float xs = (x <= 0.80f) ? x : (0.80f + 0.40f * log(1.0f + (x - 0.80f) / 0.40f));
    if (xs < 0.0180539685f) return 4.5f * xs;
    return 1.0992968268f * pow(xs, 0.45f) - 0.0992968268f;
}

inline float3 process_pixel(
    device const ushort *bayer,
    uint dx,
    uint dy,
    constant SrawGpuParams &p,
    texture3d<float, access::sample> lut_tex,
    sampler lut_samp)
{
    bool full_res = ((p.flags & 4u) != 0u);
    int sy = full_res ? int(dy) : int((ulong(dy) * ulong(p.act_h)) / ulong(p.dst_h));
    if (sy >= int(p.act_h)) sy = int(p.act_h) - 1;

    float r_raw = 0.0f, g_raw = 0.0f, b_raw = 0.0f;
    if (full_res) {
        int x = int(dx);
        int y = sy;
        float c  = sample_bayer(bayer, x, y, p);
        float n1 = sample_bayer(bayer, x, y - 1, p), s1 = sample_bayer(bayer, x, y + 1, p);
        float w1 = sample_bayer(bayer, x - 1, y, p), e1 = sample_bayer(bayer, x + 1, y, p);
        float n2 = sample_bayer(bayer, x, y - 2, p), s2 = sample_bayer(bayer, x, y + 2, p);
        float w2 = sample_bayer(bayer, x - 2, y, p), e2 = sample_bayer(bayer, x + 2, y, p);
        float nw = sample_bayer(bayer, x - 1, y - 1, p), ne = sample_bayer(bayer, x + 1, y - 1, p);
        float sw = sample_bayer(bayer, x - 1, y + 1, p), se = sample_bayer(bayer, x + 1, y + 1, p);

        int phase = ((y & 1) << 1) | (x & 1);
        if (phase == 0) {
            r_raw = c;
            g_raw = 0.25f * (n1 + s1 + w1 + e1) + 0.125f * (4.0f * c - n2 - s2 - w2 - e2);
            b_raw = 0.25f * (nw + ne + sw + se) + 0.1875f * (4.0f * c - n2 - s2 - w2 - e2);
        } else if (phase == 1) {
            g_raw = c;
            r_raw = 0.5f * (w1 + e1) + 0.125f * (5.0f * c - w2 - e2 - nw - ne - sw - se + 0.5f * (n2 + s2));
            b_raw = 0.5f * (n1 + s1) + 0.125f * (5.0f * c - n2 - s2 - nw - ne - sw - se + 0.5f * (w2 + e2));
        } else if (phase == 2) {
            g_raw = c;
            r_raw = 0.5f * (n1 + s1) + 0.125f * (5.0f * c - n2 - s2 - nw - ne - sw - se + 0.5f * (w2 + e2));
            b_raw = 0.5f * (w1 + e1) + 0.125f * (5.0f * c - w2 - e2 - nw - ne - sw - se + 0.5f * (n2 + s2));
        } else {
            b_raw = c;
            g_raw = 0.25f * (n1 + s1 + w1 + e1) + 0.125f * (4.0f * c - n2 - s2 - w2 - e2);
            r_raw = 0.25f * (nw + ne + sw + se) + 0.1875f * (4.0f * c - n2 - s2 - w2 - e2);
        }
    } else {
        int sx0 = int((ulong(dx) * ulong(p.act_w)) / ulong(p.dst_w)) & ~1;
        int sy0 = sy & ~1;
        if (sx0 + 1 >= int(p.act_w)) sx0 = int(p.act_w) - 2;
        if (sy0 + 1 >= int(p.act_h)) sy0 = int(p.act_h) - 2;
        if ((p.flags & 32u) != 0u) {
            int sx1 = min(sx0 + 2, int(p.act_w) - 2);
            int sy1 = min(sy0 + 2, int(p.act_h) - 2);
            r_raw = 0.25f * (sample_bayer(bayer, sx0, sy0, p) + sample_bayer(bayer, sx1, sy0, p) +
                             sample_bayer(bayer, sx0, sy1, p) + sample_bayer(bayer, sx1, sy1, p));
            g_raw = 0.125f * (sample_bayer(bayer, sx0 + 1, sy0, p) + sample_bayer(bayer, sx0, sy0 + 1, p) +
                              sample_bayer(bayer, sx1 + 1, sy0, p) + sample_bayer(bayer, sx1, sy0 + 1, p) +
                              sample_bayer(bayer, sx0 + 1, sy1, p) + sample_bayer(bayer, sx0, sy1 + 1, p) +
                              sample_bayer(bayer, sx1 + 1, sy1, p) + sample_bayer(bayer, sx1, sy1 + 1, p));
            b_raw = 0.25f * (sample_bayer(bayer, sx0 + 1, sy0 + 1, p) + sample_bayer(bayer, sx1 + 1, sy0 + 1, p) +
                             sample_bayer(bayer, sx0 + 1, sy1 + 1, p) + sample_bayer(bayer, sx1 + 1, sy1 + 1, p));
        } else {
            r_raw = sample_bayer(bayer, sx0, sy0, p);
            g_raw = 0.5f * (sample_bayer(bayer, sx0 + 1, sy0, p) + sample_bayer(bayer, sx0, sy0 + 1, p));
            b_raw = sample_bayer(bayer, sx0 + 1, sy0 + 1, p);
        }
    }

    float r_lin = r_raw * p.rg;
    float g_lin = g_raw * p.gg;
    float b_lin = b_raw * p.bg;

    float raw_lum = 0.25f * r_lin + 0.60f * g_lin + 0.15f * b_lin;
    if (raw_lum < 0.0040f) {
        float cw = clamp((raw_lum - 0.0004f) * (1.0f / 0.0036f), 0.0f, 1.0f);
        cw = cw * cw * (3.0f - 2.0f * cw);
        r_lin = raw_lum + (r_lin - raw_lum) * cw;
        g_lin = raw_lum + (g_lin - raw_lum) * cw;
        b_lin = raw_lum + (b_lin - raw_lum) * cw;
    }

    if (p.hl_rec > 0.0f) {
        float max_raw = max(r_raw, max(g_raw, b_raw));
        if (max_raw > 0.92f) {
            float sat = clamp((max_raw - 0.92f) * (1.0f / 0.075f), 0.0f, 1.0f) * p.hl_rec;
            float lum = 0.27f * r_lin + 0.63f * g_lin + 0.10f * b_lin;
            float peak = max(lum, max(r_lin, max(g_lin, b_lin)));
            float min_raw = min(r_raw, min(g_raw, b_raw));
            float full_clip = clamp((min_raw - 0.90f) * (1.0f / 0.085f), 0.0f, 1.0f);
            float target = lum + (peak - lum) * (1.0f - full_clip);
            r_lin = r_lin + (target - r_lin) * sat;
            g_lin = g_lin + (target - g_lin) * sat;
            b_lin = b_lin + (target - b_lin) * sat;
        }
    }

    r_lin = max(0.0f, r_lin) * p.exp_gain;
    g_lin = max(0.0f, g_lin) * p.exp_gain;
    b_lin = max(0.0f, b_lin) * p.exp_gain;

    float r = p.m00 * r_lin + p.m01 * g_lin + p.m02 * b_lin;
    float g = p.m10 * r_lin + p.m11 * g_lin + p.m12 * b_lin;
    float b = p.m20 * r_lin + p.m21 * g_lin + p.m22 * b_lin;

    if (fabs(p.contrast) > 0.05f) {
        float c_gain = exp2(p.contrast / 100.0f);
        if (r > 0.0f) r = 0.18f * pow(max(1e-6f, r / 0.18f), c_gain);
        if (g > 0.0f) g = 0.18f * pow(max(1e-6f, g / 0.18f), c_gain);
        if (b > 0.0f) b = 0.18f * pow(max(1e-6f, b / 0.18f), c_gain);
    }
    if (fabs(p.saturation) > 0.05f) {
        float s_gain = max(0.0f, 1.0f + p.saturation / 100.0f);
        float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        r = luma + (r - luma) * s_gain;
        g = luma + (g - luma) * s_gain;
        b = luma + (b - luma) * s_gain;
    }

    bool wb_pre = ((p.flags & 16u) != 0u);
    if (p.color_mode == 1u) {
        r = linear_to_slog3(max(0.0f, r));
        g = linear_to_slog3(max(0.0f, g));
        b = linear_to_slog3(max(0.0f, b));
    } else if (p.color_mode == 0u) {
        if (wb_pre) {
            r = linear_to_scinetone(r);
            g = linear_to_scinetone(g);
            b = linear_to_scinetone(b);
        } else {
            r = linear_to_rec709_soft(r);
            g = linear_to_rec709_soft(g);
            b = linear_to_rec709_soft(b);
        }
    } else if (p.color_mode == 3u) {
        r = linear_to_rec709_soft(r);
        g = linear_to_rec709_soft(g);
        b = linear_to_rec709_soft(b);
    } else {
        r = max(0.0f, r);
        g = max(0.0f, g);
        b = max(0.0f, b);
    }

    if ((p.flags & 8u) != 0u && p.lut_mix > 0.0f) {
        float3 dmin = float3(p.lut_dmin0, p.lut_dmin1, p.lut_dmin2);
        float3 dinv = float3(p.lut_dinv0, p.lut_dinv1, p.lut_dinv2);
        float3 uvw  = clamp((float3(r, g, b) - dmin) * dinv, 0.0f, 1.0f) * p.lut_scale + p.lut_bias;
        float3 lrgb = lut_tex.sample(lut_samp, uvw).rgb;
        r = mix(r, lrgb.x, p.lut_mix);
        g = mix(g, lrgb.y, p.lut_mix);
        b = mix(b, lrgb.z, p.lut_mix);
    }

    return float3(b, g, r);
}

kernel void sraw_debayer_f32(
    device const ushort             *bayer    [[buffer(0)]],
    device float4                   *dst      [[buffer(1)]],
    constant SrawGpuParams          &p        [[buffer(2)]],
    texture3d<float, access::sample> lut_tex  [[texture(0)]],
    sampler                          lut_samp [[sampler(0)]],
    uint2                            gid      [[thread_position_in_grid]])
{
    if (gid.x >= p.dst_w || gid.y >= p.dst_h) return;
    float3 bgr = process_pixel(bayer, gid.x, gid.y, p, lut_tex, lut_samp);
    uint out_row = ((p.flags & 2u) != 0u) ? (p.dst_h - 1u - gid.y) : gid.y;
    dst[out_row * p.dst_stride_px + gid.x] = float4(bgr.x, bgr.y, bgr.z, 1.0f);
}

kernel void sraw_debayer_u8(
    device const ushort             *bayer    [[buffer(0)]],
    device uchar4                   *dst      [[buffer(1)]],
    constant SrawGpuParams          &p        [[buffer(2)]],
    texture3d<float, access::sample> lut_tex  [[texture(0)]],
    sampler                          lut_samp [[sampler(0)]],
    uint2                            gid      [[thread_position_in_grid]])
{
    if (gid.x >= p.dst_w || gid.y >= p.dst_h) return;
    float3 bgr = clamp(process_pixel(bayer, gid.x, gid.y, p, lut_tex, lut_samp) * 255.0f + 0.5f, 0.0f, 255.0f);
    uint out_row = ((p.flags & 2u) != 0u) ? (p.dst_h - 1u - gid.y) : gid.y;
    dst[out_row * p.dst_stride_px + gid.x] = uchar4(uchar(bgr.x), uchar(bgr.y), uchar(bgr.z), 255u);
}

// ==================== Apple Metal GPU Bayer Unpack Kernels (RDC4 / RDC5 / RDC6 / RDC7 / RAW16) ====================

struct SrawUnpackParams {
    uint width;
    uint height;
    uint rows_half;
    uint cols_tile;
    uint payload_len;
    uint raw_fmt;
};

struct MslRdc4Bucket {
    short  lo_g_x2;
    short  lo_diff_x2;
    short  hi_g_x2;
    short  hi_diff_x2;
    ushort a_scale;
    ushort lo_w;
    ushort hi_w;
    ushort pad;
};

constant int kMslScale14X2[16] = {
    2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384
};
constant uchar kMslIdxB[31] = {
    4, 15, 14, 13, 12, 23, 22, 21, 20, 31, 30, 29, 28, 39, 38, 37,
    36, 47, 46, 45, 44, 55, 54, 53, 52, 63, 62, 61, 60, 59, 58
};
constant uchar kMslIdxA[26] = {
    11, 10, 9, 8, 19, 18, 17, 16, 27, 26, 25, 24, 35, 34, 33, 32,
    43, 42, 41, 40, 51, 50, 49, 48, 57, 56
};
constant uchar kMslRdc4Lut4[16] = {
    0, 16, 32, 48, 64, 80, 96, 112, 128, 144, 160, 176, 192, 208, 224, 242
};
constant int kMslGStep7[16] = {
    0, 1, 2, 4, 7, 12, 20, 32, 50, 76, 112, 162, 230, 320, 440, 586
};
constant int kMslCStep1[16] = {
    0, 2, 4, 7, 12, 20, 32, 48, 70, 100, 140, 200, 280, 400, 560, 800
};
constant int kMslCStep3[16] = {
    0, 1, 2, 4, 7, 12, 20, 33, 54, 88, 140, 220, 340, 520, 800, 1366
};

inline ushort rd_u16_le(device const uchar *p) {
    return ushort(p[0]) | (ushort(p[1]) << 8);
}
inline uint rd_u24_le(device const uchar *p) {
    return uint(p[0]) | (uint(p[1]) << 8) | (uint(p[2]) << 16);
}
inline uint rd_u32_le(device const uchar *p) {
    return uint(p[0]) | (uint(p[1]) << 8) | (uint(p[2]) << 16) | (uint(p[3]) << 24);
}
inline ulong rd_u64_le(device const uchar *p) {
    return ulong(rd_u32_le(p)) | (ulong(rd_u32_le(p + 4)) << 32);
}

kernel void sraw_unpack_raw16(
    device const uchar      *payload   [[buffer(0)]],
    device ushort           *out_bayer [[buffer(1)]],
    constant SrawUnpackParams &up      [[buffer(2)]],
    uint2                    gid       [[thread_position_in_grid]])
{
    uint cols_half = up.width >> 1;
    if (gid.x >= cols_half || gid.y >= up.rows_half) return;
    device const uchar *sp = payload + (ulong(gid.y) * cols_half + gid.x) * 8ul;
    device ushort *d0 = out_bayer + ulong(gid.y * 2u + 0u) * up.width + gid.x * 2u;
    device ushort *d1 = out_bayer + ulong(gid.y * 2u + 1u) * up.width + gid.x * 2u;
    d0[0] = rd_u16_le(sp + 0);
    d0[1] = rd_u16_le(sp + 2);
    d1[0] = rd_u16_le(sp + 4);
    d1[1] = rd_u16_le(sp + 6);
}

inline void msl_decode_rdc6_half64(
    thread const uchar       *half64,
    device ushort            *dst64,
    bool                      swap_ab,
    device const ushort      *inv_compand,
    device const uchar       *imin_gather)
{
    ulong w0 = ulong(uint(half64[0]) | (uint(half64[1]) << 8) | (uint(half64[2]) << 16) | (uint(half64[3]) << 24)) |
               (ulong(uint(half64[4]) | (uint(half64[5]) << 8) | (uint(half64[6]) << 16) | (uint(half64[7]) << 24)) << 32);
    uint b_step   = uint((w0 >> 59) & 0xFul);
    int  b_b14_x2 = int(((w0 >> 45) & 0x3FFFul) << 1);
    uint b_imin   = uint((w0 >> 40) & 31ul);
    int  b_scale  = kMslScale14X2[b_step];

    uchar vb32[32];
    for (int i = 0; i < 31; ++i) vb32[i] = half64[kMslIdxB[i]];
    vb32[31] = 0u;

    uint a_step   = uint((w0 >> 28) & 0xFul);
    int  a_b14_x2 = int(((w0 >> 14) & 0x3FFFul) << 1);
    uint a_imin   = uint((w0 >> 9)  & 31ul);
    int  a_scale  = kMslScale14X2[a_step];

    uchar buf29[29];
    buf29[0] = uchar(half64[1] & 1u);
    buf29[1] = half64[0];
    for (int i = 0; i < 26; ++i) buf29[2 + i] = half64[kMslIdxA[i]];
    buf29[28] = 0u;

    uchar va32[32];
    for (int g = 0; g < 4; ++g) {
        thread const uchar *gp = buf29 + g * 7;
        thread uchar *vp = va32 + g * 8;
        vp[0] = uchar(((gp[0] << 6) | (gp[1] >> 2)) & 0x7Fu);
        vp[1] = uchar(((gp[1] << 5) | (gp[2] >> 3)) & 0x7Fu);
        vp[2] = uchar(((gp[2] << 4) | (gp[3] >> 4)) & 0x7Fu);
        vp[3] = uchar(((gp[3] << 3) | (gp[4] >> 5)) & 0x7Fu);
        vp[4] = uchar(((gp[4] << 2) | (gp[5] >> 6)) & 0x7Fu);
        vp[5] = uchar(((gp[5] << 1) | (gp[6] >> 7)) & 0x7Fu);
        vp[6] = uchar(gp[6] & 0x7Fu);
        vp[7] = uchar((gp[7] >> 1) & 0x7Fu);
    }
    va32[31] = 0u;

    device const uchar *ga = imin_gather + a_imin * 32u;
    device const uchar *gb = imin_gather + b_imin * 32u;
    for (int k = 0; k < 32; ++k) {
        int ax2 = clamp(a_b14_x2 + int(va32[ga[k]]) * a_scale, 0, 32768);
        int bx2 = clamp(b_b14_x2 + int(vb32[gb[k]]) * b_scale, 0, 32768);
        ushort av = inv_compand[uint(ax2)];
        ushort bv = inv_compand[uint(bx2)];
        if (!swap_ab) { dst64[k * 2 + 0] = av; dst64[k * 2 + 1] = bv; }
        else          { dst64[k * 2 + 0] = bv; dst64[k * 2 + 1] = av; }
    }
}

kernel void sraw_unpack_rdc6(
    device const uchar        *payload     [[buffer(0)]],
    device ushort             *out_bayer   [[buffer(1)]],
    constant SrawUnpackParams &up          [[buffer(2)]],
    device const ushort       *inv_compand [[buffer(3)]],
    device const uchar        *imin_gather [[buffer(4)]],
    uint2                      gid         [[thread_position_in_grid]])
{
    if (gid.x >= up.cols_tile || gid.y >= up.rows_half) return;
    device const uchar *tile = payload + (ulong(gid.y) * up.cols_tile + gid.x) * 128ul;
    uchar h0[64], h1[64];
    for (int blk = 0; blk < 8; ++blk) {
        for (int b = 0; b < 8; ++b) {
            h0[blk * 8 + b] = tile[blk * 16 + b];
            h1[blk * 8 + b] = tile[blk * 16 + 8 + b];
        }
    }
    device ushort *d0 = out_bayer + ulong(gid.y * 2u + 0u) * up.width + gid.x * 64u;
    device ushort *d1 = out_bayer + ulong(gid.y * 2u + 1u) * up.width + gid.x * 64u;
    msl_decode_rdc6_half64(h0, d0, false, inv_compand, imin_gather);
    msl_decode_rdc6_half64(h1, d1, true,  inv_compand, imin_gather);
}

inline void msl_decode_rdc5_half32(
    device const uchar  *in32,
    device ushort       *dst64,
    bool                 swap_ab,
    device const ushort *inv_compand)
{
    int g12[32];
    for (int s = 0; s < 4; ++s) {
        ushort hdr = rd_u16_le(in32 + s * 2);
        int gmin   = int(hdr & 0xFFFu);
        int step   = kMslGStep7[(hdr >> 12) & 0xFu];
        uint pk24  = rd_u24_le(in32 + 8 + s * 3);
        for (int j = 0; j < 8; ++j) {
            uint q = (pk24 >> (j * 3)) & 7u;
            g12[s * 8 + j] = clamp(gmin + int(q) * step, 0, 4095);
        }
    }
    for (int h = 0; h < 2; ++h) {
        ushort chdr = rd_u16_le(in32 + 20 + h * 2);
        int cmin    = int(chdr & 0xFFFu);
        if (cmin & 0x800) cmin -= 4096;
        int step    = kMslCStep3[(chdr >> 12) & 0xFu];
        uint pk32   = rd_u32_le(in32 + 24 + h * 4);
        for (int j = 0; j < 16; ++j) {
            int k = h * 16 + j;
            uint q = (pk32 >> (j * 2)) & 3u;
            int ga = (!swap_ab) ? ((k > 0)  ? ((g12[k - 1] + g12[k]) >> 1) : g12[0])
                                : ((k < 31) ? ((g12[k] + g12[k + 1]) >> 1) : g12[31]);
            int a12 = clamp(ga + cmin + int(q) * step, 0, 4095);
            ushort av = inv_compand[uint(a12 << 3)];
            ushort bv = inv_compand[uint(g12[k] << 3)];
            if (!swap_ab) { dst64[k * 2 + 0] = av; dst64[k * 2 + 1] = bv; }
            else          { dst64[k * 2 + 0] = bv; dst64[k * 2 + 1] = av; }
        }
    }
}

kernel void sraw_unpack_rdc5(
    device const uchar        *payload     [[buffer(0)]],
    device ushort             *out_bayer   [[buffer(1)]],
    constant SrawUnpackParams &up          [[buffer(2)]],
    device const ushort       *inv_compand [[buffer(3)]],
    uint2                      gid         [[thread_position_in_grid]])
{
    if (gid.x >= up.cols_tile || gid.y >= up.rows_half) return;
    device const uchar *tile64 = payload + (ulong(gid.y) * up.cols_tile + gid.x) * 64ul;
    device ushort *d0 = out_bayer + ulong(gid.y * 2u + 0u) * up.width + gid.x * 64u;
    device ushort *d1 = out_bayer + ulong(gid.y * 2u + 1u) * up.width + gid.x * 64u;
    msl_decode_rdc5_half32(tile64 + 0,  d0, false, inv_compand);
    msl_decode_rdc5_half32(tile64 + 32, d1, true,  inv_compand);
}

inline MslRdc4Bucket msl_summarize_rdc4_half30(
    device const uchar *in30,
    bool                swap_ab,
    device const uchar *imin_gather)
{
    uint b_hdr    = rd_u24_le(in30 + 0);
    uint b_imin   = b_hdr & 31u;
    int  b_b14_x2 = int(((b_hdr >> 5) & 0x3FFFu) << 1);
    int  b_scale  = kMslScale14X2[(b_hdr >> 19) & 0xFu];

    uint a_hdr    = rd_u24_le(in30 + 3);
    uint a_imin   = (a_hdr >> 1) & 31u;
    int  a_b14_x2 = int(((a_hdr >> 6) & 0x3FFFu) << 1);
    int  a_scale  = kMslScale14X2[(a_hdr >> 20) & 0xFu];

    uchar vb32[32];
    for (int i = 0; i < 16; ++i) {
        uchar b = in30[6 + i];
        vb32[i * 2 + 0] = kMslRdc4Lut4[b & 0xFu];
        if (i * 2 + 1 < 31) vb32[i * 2 + 1] = kMslRdc4Lut4[b >> 4];
    }
    vb32[31] = 0u;

    uchar qa_mid[32];
    for (int i = 0; i < 8; ++i) {
        uchar b = in30[22 + i];
        for (int s = 0; s < 4; ++s) {
            int idx = i * 4 + s;
            uchar code = (b >> (s * 2)) & 3u;
            if ((i & 1) == 0 && s == 0) qa_mid[idx] = (code >= 2u) ? 96u : 32u;
            else                        qa_mid[idx] = uchar(code * 32u + 16u);
        }
    }
    qa_mid[31] = 0u;

    device const uchar *ga = imin_gather + a_imin * 32u;
    device const uchar *gb = imin_gather + b_imin * 32u;
    int gx2[32], g_at_a[32];
    int gmin = 32768, gmax = 0;
    for (int k = 0; k < 32; ++k) {
        gx2[k] = clamp(b_b14_x2 + int(vb32[gb[k]]) * b_scale, 0, 32768);
    }
    for (int k = 0; k < 32; ++k) {
        int ga_v = (!swap_ab) ? ((k > 0)  ? ((gx2[k - 1] + gx2[k]) >> 1) : gx2[0])
                              : ((k < 31) ? ((gx2[k] + gx2[k + 1]) >> 1) : gx2[31]);
        g_at_a[k] = ga_v;
        gmin = min(gmin, ga_v);
        gmax = max(gmax, ga_v);
    }
    int gsplit = (gmin + gmax) >> 1;
    uint base_q = (a_scale <= 8) ? 96u : (a_scale <= 16) ? 64u : (a_scale <= 32) ? 32u : (a_scale <= 64) ? 10u : (a_scale <= 128) ? 3u : 1u;

    long lg = 0, ld = 0, lw = 0;
    long hg = 0, hd = 0, hw = 0;
    for (int k = 0; k < 32; ++k) {
        uchar ai = ga[k];
        int a_mid = (ai == 31u) ? clamp(a_b14_x2, 0, 32768)
                                : clamp(a_b14_x2 + int(qa_mid[ai]) * a_scale, 0, 32768);
        int w = (ai == 31u) ? 96 : int(((((ai & 7u) == 0u) ? 1u : 3u) * base_q) / 3u + 1u);
        int diff = a_mid - g_at_a[k];
        if (g_at_a[k] <= gsplit) {
            lg += long(g_at_a[k]) * w; ld += long(diff) * w; lw += w;
        } else {
            hg += long(g_at_a[k]) * w; hd += long(diff) * w; hw += w;
        }
    }
    if (hw == 0) { hg = lg; hd = ld; hw = lw; }
    if (lw == 0) { lg = hg; ld = hd; lw = hw; }

    MslRdc4Bucket s;
    s.lo_g_x2    = short(clamp(lg / max(1l, lw), 0l, 32767l));
    s.lo_diff_x2 = short(clamp(ld / max(1l, lw), -16384l, 16384l));
    s.hi_g_x2    = short(clamp(hg / max(1l, hw), 0l, 32767l));
    s.hi_diff_x2 = short(clamp(hd / max(1l, hw), -16384l, 16384l));
    s.a_scale    = ushort(a_scale);
    s.lo_w       = ushort(min(65535l, max(1l, lw / 8l)));
    s.hi_w       = ushort(min(65535l, max(1l, hw / 8l)));
    s.pad        = 0u;
    return s;
}

kernel void sraw_unpack_rdc4_sum(
    device const uchar        *payload     [[buffer(0)]],
    device MslRdc4Bucket      *sum_grid    [[buffer(1)]],
    constant SrawUnpackParams &up          [[buffer(2)]],
    device const uchar        *imin_gather [[buffer(3)]],
    uint2                      gid         [[thread_position_in_grid]])
{
    if (gid.x >= up.cols_tile || gid.y >= up.rows_half) return;
    ulong n_tiles = ulong(up.rows_half) * up.cols_tile;
    ulong idx = ulong(gid.y) * up.cols_tile + gid.x;
    device const uchar *tp = payload + idx * 60ul;
    sum_grid[idx]           = msl_summarize_rdc4_half30(tp + 0,  false, imin_gather);
    sum_grid[n_tiles + idx] = msl_summarize_rdc4_half30(tp + 30, true,  imin_gather);
}

inline void msl_decode_rdc4_half30_bilateral(
    uint                        rh,
    uint                        ct,
    uint                        rows_half,
    uint                        cols_tile,
    device const uchar         *in30,
    bool                        swap_ab,
    device const MslRdc4Bucket *sgrid,
    device const ushort        *inv_compand,
    device const uchar         *imin_gather,
    device ushort              *dst64)
{
    uint b_hdr    = rd_u24_le(in30 + 0);
    uint b_imin   = b_hdr & 31u;
    int  b_b14_x2 = int(((b_hdr >> 5) & 0x3FFFu) << 1);
    int  b_scale  = kMslScale14X2[(b_hdr >> 19) & 0xFu];

    uint a_hdr    = rd_u24_le(in30 + 3);
    uint a_imin   = (a_hdr >> 1) & 31u;
    int  a_b14_x2 = int(((a_hdr >> 6) & 0x3FFFu) << 1);
    int  a_scale  = kMslScale14X2[(a_hdr >> 20) & 0xFu];

    uchar vb32[32];
    for (int i = 0; i < 16; ++i) {
        uchar b = in30[6 + i];
        vb32[i * 2 + 0] = kMslRdc4Lut4[b & 0xFu];
        if (i * 2 + 1 < 31) vb32[i * 2 + 1] = kMslRdc4Lut4[b >> 4];
    }
    vb32[31] = 0u;

    uchar qa_lo[32], qa_hi[32], qa_mid[32];
    for (int i = 0; i < 8; ++i) {
        uchar b = in30[22 + i];
        for (int s = 0; s < 4; ++s) {
            int idx = i * 4 + s;
            uchar code = (b >> (s * 2)) & 3u;
            if ((i & 1) == 0 && s == 0) {
                bool hi_half = (code >= 2u);
                qa_lo[idx]  = hi_half ? 64u : 0u;
                qa_hi[idx]  = hi_half ? 127u : 63u;
                qa_mid[idx] = hi_half ? 96u : 32u;
            } else {
                qa_lo[idx]  = uchar(code * 32u);
                qa_hi[idx]  = uchar(code * 32u + 31u);
                qa_mid[idx] = uchar(code * 32u + 16u);
            }
        }
    }
    qa_lo[31] = 0u; qa_hi[31] = 0u; qa_mid[31] = 0u;

    device const uchar *ga_tbl = imin_gather + a_imin * 32u;
    device const uchar *gb_tbl = imin_gather + b_imin * 32u;
    int g_x2[32], g_at_a[32], a_lo[32], a_hi[32], a_mid[32], local_diff[32];
    uchar u_ga[32];
    for (int k = 0; k < 32; ++k) {
        uchar ai = ga_tbl[k];
        u_ga[k] = ai;
        g_x2[k] = clamp(b_b14_x2 + int(vb32[gb_tbl[k]]) * b_scale, 0, 32768);
        if (ai == 31u) {
            a_lo[k] = a_hi[k] = a_mid[k] = clamp(a_b14_x2, 0, 32768);
        } else {
            a_lo[k]  = clamp(a_b14_x2 + int(qa_lo[ai])  * a_scale, 0, 32768);
            a_hi[k]  = clamp(a_b14_x2 + int(qa_hi[ai])  * a_scale, 0, 32768);
            a_mid[k] = clamp(a_b14_x2 + int(qa_mid[ai]) * a_scale, 0, 32768);
        }
    }
    for (int k = 0; k < 32; ++k) {
        g_at_a[k] = (!swap_ab) ? ((k > 0)  ? ((g_x2[k - 1] + g_x2[k]) >> 1) : g_x2[0])
                               : ((k < 31) ? ((g_x2[k] + g_x2[k + 1]) >> 1) : g_x2[31]);
        local_diff[k] = a_mid[k] - g_at_a[k];
    }

    for (int k = 0; k < 32; ++k) {
        int bx2 = g_x2[k];
        int ax2 = a_mid[k];
        uchar ai = u_ga[k];
        if (ai == 31u) {
            ax2 = a_lo[k];
        } else {
            int half_bin = (a_hi[k] - a_lo[k]) >> 1;
            bool is_1bit = ((ai & 7u) == 0u);
            if (a_scale <= 12) {
                if (is_1bit && a_scale >= 6) {
                    int kL = (k > 0) ? (k - 1) : (k + 1);
                    int kR = (k < 31) ? (k + 1) : (k - 1);
                    int avg_d = (local_diff[kL] + local_diff[kR]) >> 1;
                    ax2 = clamp(g_at_a[k] + avg_d, a_lo[k], a_hi[k]);
                }
            } else if (half_bin >= 200) {
                int gp = g_at_a[k];
                float w_tot = 0.0f;
                float d_tot = 0.0f;
                if (a_scale <= 48) {
                    float intra_q = (a_scale <= 16) ? 40.0f : (a_scale <= 24) ? 22.0f : (a_scale <= 32) ? 10.0f : 4.0f;
                    int m0 = max(0, k - 4), m1 = min(31, k + 4);
                    for (int m = m0; m <= m1; ++m) {
                        if (m == k) continue;
                        uchar mai = u_ga[m];
                        if (mai != 31u && (mai & 7u) == 0u) continue;
                        int dg = abs(g_at_a[m] - gp);
                        if (dg < 2200) {
                            float wm = ((mai == 31u) ? 80.0f : intra_q) * (1.0f - float(dg) * (1.0f / 2200.0f));
                            int md = (mai == 31u) ? (a_lo[m] - g_at_a[m]) : local_diff[m];
                            d_tot += wm * float(md);
                            w_tot += wm;
                        }
                    }
                }
                int r0 = max(0, int(rh) - 8);
                int r1 = min(int(rows_half) - 1, int(rh) + 8);
                int c0 = max(0, int(ct) - 2);
                int c1 = min(int(cols_tile) - 1, int(ct) + 2);
                for (int nr = r0; nr <= r1; ++nr) {
                    float wy = 1.0f / (1.0f + 0.30f * float(abs(nr - int(rh))));
                    for (int nc = c0; nc <= c1; ++nc) {
                        float wx = 1.0f / (1.0f + 0.75f * float(abs(nc - int(ct))));
                        MslRdc4Bucket ns = sgrid[ulong(nr) * cols_tile + uint(nc)];
                        int dg0 = abs(int(ns.lo_g_x2) - gp);
                        if (dg0 < 3200) {
                            float wl = 1.0f - float(dg0) * (1.0f / 3200.0f);
                            float w = float(ns.lo_w) * wy * wx * wl * wl;
                            d_tot += w * float(ns.lo_diff_x2);
                            w_tot += w;
                        }
                        int dg1 = abs(int(ns.hi_g_x2) - gp);
                        if (dg1 < 3200) {
                            float wl = 1.0f - float(dg1) * (1.0f / 3200.0f);
                            float w = float(ns.hi_w) * wy * wx * wl * wl;
                            d_tot += w * float(ns.hi_diff_x2);
                            w_tot += w;
                        }
                    }
                }
                float pred_diff = (w_tot > 0.5f) ? (d_tot / w_tot) : 0.0f;
                float blend = clamp((float(half_bin) - 180.0f) * (1.0f / 520.0f), 0.0f, 1.0f);
                int target_a  = gp + int(rint(pred_diff));
                int blended_a = int(rint((1.0f - blend) * float(ax2) + blend * float(target_a)));
                ax2 = clamp(blended_a, a_lo[k], a_hi[k]);
            }
        }
        ushort av = inv_compand[uint(ax2)];
        ushort bv = inv_compand[uint(bx2)];
        if (!swap_ab) { dst64[k * 2 + 0] = av; dst64[k * 2 + 1] = bv; }
        else          { dst64[k * 2 + 0] = bv; dst64[k * 2 + 1] = av; }
    }
}

kernel void sraw_unpack_rdc4_bilateral(
    device const uchar         *payload     [[buffer(0)]],
    device const MslRdc4Bucket *sum_grid    [[buffer(1)]],
    device ushort              *out_bayer   [[buffer(2)]],
    constant SrawUnpackParams  &up          [[buffer(3)]],
    device const ushort        *inv_compand [[buffer(4)]],
    device const uchar         *imin_gather [[buffer(5)]],
    uint2                       gid         [[thread_position_in_grid]])
{
    if (gid.x >= up.cols_tile || gid.y >= up.rows_half) return;
    ulong n_tiles = ulong(up.rows_half) * up.cols_tile;
    device const uchar *tp = payload + (ulong(gid.y) * up.cols_tile + gid.x) * 60ul;
    device ushort *d0 = out_bayer + ulong(gid.y * 2u + 0u) * up.width + gid.x * 64u;
    device ushort *d1 = out_bayer + ulong(gid.y * 2u + 1u) * up.width + gid.x * 64u;
    msl_decode_rdc4_half30_bilateral(gid.y, gid.x, up.rows_half, up.cols_tile, tp + 0,  false, sum_grid,           inv_compand, imin_gather, d0);
    msl_decode_rdc4_half30_bilateral(gid.y, gid.x, up.rows_half, up.cols_tile, tp + 30, true,  sum_grid + n_tiles, inv_compand, imin_gather, d1);
}

inline uint rdc7_msl_half_len(uchar mb) {
    constexpr uchar kBBytes[8] = { 2u, 7u, 11u, 15u, 19u, 20u, 20u, 20u };
    constexpr uchar kCBytes[4] = { 2u, 3u, 6u, 12u };
    return 1u + uint(kBBytes[mb & 7u]) + uint(kCBytes[(mb >> 4) & 3u]);
}

inline void rdc7_msl_unpack_lane(
    device const uchar *in,
    uint                avail,
    uint                k,
    device const uchar *imin_gather,
    thread int         &glo,
    thread int         &gmid,
    thread int         &ghi,
    thread int         &dc,
    thread uchar       &bm_out,
    thread uchar       &cm_out)
{
    if (avail < 5u) {
        glo = gmid = ghi = 0; dc = 0; bm_out = 0u; cm_out = 0u;
        return;
    }
    uchar mb = in[0];
    if (rdc7_msl_half_len(mb) > avail) {
        glo = gmid = ghi = 0; dc = 0; bm_out = 0u; cm_out = 0u;
        return;
    }
    uint b_mode  = mb & 7u;
    uint b_sh_hi = (mb >> 3) & 1u;
    uint c_mode  = (mb >> 4) & 3u;
    bm_out = uchar(b_mode);
    cm_out = uchar(c_mode);

    uint pos = 1u;
    if (b_mode == 0u) {
        int b_x2 = clamp(int(rd_u16_le(in + 1u)) << 1, 0, 32768);
        glo = gmid = ghi = b_x2;
        pos = 3u;
    } else if (b_mode <= 4u) {
        uint bh       = rd_u24_le(in + 1u);
        uint b_imin   = bh & 31u;
        int  b_x2     = int(((bh >> 5) & 0x3FFFu) << 1);
        uint b_step   = (bh >> 19) & 0xFu;
        uint b_sub_sh = ((bh >> 23) & 1u) | (b_sh_hi << 1);
        int  b_sc     = kMslScale14X2[b_step];
        uint bi       = imin_gather[b_imin * 32u + k];
        if (bi == 31u) {
            glo = gmid = ghi = clamp(b_x2, 0, 32768);
        } else {
            uint vlo = 0u, vmd = 0u, vhi = 0u;
            if (b_mode == 1u) {
                uint q = (rd_u32_le(in + 4u) >> bi) & 1u;
                vlo = (q * 128u) >> b_sub_sh; vmd = (q * 128u + 64u) >> b_sub_sh; vhi = (q * 128u + 127u) >> b_sub_sh;
            } else if (b_mode == 2u) {
                uint q = uint((rd_u64_le(in + 4u) >> (bi * 2u)) & 3ul);
                vlo = (q * 64u) >> b_sub_sh;  vmd = (q * 64u + 32u) >> b_sub_sh;  vhi = (q * 64u + 63u) >> b_sub_sh;
            } else if (b_mode == 3u) {
                uint g = bi >> 3, j = bi & 7u;
                uint q = (rd_u24_le(in + 4u + g * 3u) >> (j * 3u)) & 7u;
                vlo = (q * 32u) >> b_sub_sh;  vmd = (q * 32u + 16u) >> b_sub_sh;  vhi = (q * 32u + 31u) >> b_sub_sh;
            } else {
                uchar b = in[4u + (bi >> 1)];
                uint q = ((bi & 1u) == 0u) ? uint(b & 0xFu) : uint(b >> 4);
                vlo = (q * 16u) >> b_sub_sh;  vmd = (q * 16u + 8u) >> b_sub_sh;   vhi = (q * 16u + 15u) >> b_sub_sh;
            }
            glo  = clamp(b_x2 + int(vlo) * b_sc, 0, 32768);
            gmid = clamp(b_x2 + int(vmd) * b_sc, 0, 32768);
            ghi  = clamp(b_x2 + int(vhi) * b_sc, 0, 32768);
        }
        pos = 4u + (b_mode == 1u ? 4u : (b_mode == 2u ? 8u : (b_mode == 3u ? 12u : 16u)));
    } else {
        uint s = k >> 3, j = k & 7u;
        uint sh = uint((rd_u64_le(in + 1u) >> (s * 16u)) & 0xFFFFul);
        int gmin = int(sh & 0xFFFu);
        int gst  = kMslGStep7[(sh >> 12) & 0xFu];
        uint q   = (rd_u24_le(in + 9u + s * 3u) >> (j * 3u)) & 7u;
        int b12  = min(4095, gmin + int(q) * gst);
        glo = gmid = ghi = b12 << 3;
        pos = 21u;
    }

    if (c_mode == 0u) {
        dc = int(short(rd_u16_le(in + pos)));
    } else if (c_mode == 1u) {
        uint pk24 = rd_u24_le(in + pos);
        int mL = int(pk24 & 0xFFFu);         if (mL & 0x800) mL -= 4096;
        int mR = int((pk24 >> 12) & 0xFFFu); if (mR & 0x800) mR -= 4096;
        int num = (2 * int(k) - 15) * (mR - mL);
        dc = clamp(mL + ((num >= 0) ? ((num + 16) / 32) : ((num - 16) / 32)), -2048, 2047);
    } else if (c_mode == 2u) {
        ushort chdr = rd_u16_le(in + pos);
        uint   pk32 = rd_u32_le(in + pos + 2u);
        int cmin = int(chdr & 0xFFFu); if (cmin & 0x800) cmin -= 4096;
        int cst  = kMslCStep1[(chdr >> 12) & 0xFu];
        dc = cmin + int((pk32 >> k) & 1u) * cst;
    } else {
        uint s = k >> 4, j = k & 15u;
        uint sh = (rd_u32_le(in + pos) >> (s * 16u)) & 0xFFFFu;
        int cmin = int(sh & 0xFFFu); if (cmin & 0x800) cmin -= 4096;
        int cst  = kMslCStep3[(sh >> 12) & 0xFu];
        uint pk  = rd_u32_le(in + pos + 4u + s * 4u);
        dc = cmin + int((pk >> (j * 2u)) & 3u) * cst;
    }
}

kernel void sraw_unpack_rdc7(
    device const uchar        *payload     [[buffer(0)]],
    device ushort             *out_bayer   [[buffer(1)]],
    constant SrawUnpackParams &up          [[buffer(2)]],
    device const ushort       *inv_compand [[buffer(3)]],
    device const uchar        *imin_gather [[buffer(4)]],
    uint                       rh          [[threadgroup_position_in_grid]],
    uint                       k           [[thread_index_in_threadgroup]])
{
    if (rh >= up.rows_half || k >= 32u || up.cols_tile == 0u || up.cols_tile > 128u) return;
    uint off0 = rd_u32_le(payload + 16u + rh * 4u);
    uint off1 = rd_u32_le(payload + 16u + (rh + 1u) * 4u);
    if (off0 >= off1 || off1 > up.payload_len) return;

    device const uchar *row_in = payload + off0;
    uint row_len = off1 - off0;
    device ushort *d0 = out_bayer + ulong(rh * 2u + 0u) * up.width;
    device ushort *d1 = out_bayer + ulong(rh * 2u + 1u) * up.width;

    threadgroup uint   tg_off0[128];
    threadgroup uint   tg_off1[128];
    threadgroup ushort tg_g0_L[128], tg_g0_R[128], tg_g1_L[128], tg_g1_R[128];
    threadgroup ushort tg_g0_eL[128], tg_g0_eR[128], tg_g1_eL[128], tg_g1_eR[128];
    threadgroup uchar  tg_g0_sm[128], tg_g1_sm[128];
    threadgroup short  tg_dc0_L[128], tg_dc0_R[128], tg_dc1_L[128], tg_dc1_R[128];
    threadgroup uchar  tg_bm0[128], tg_bm1[128], tg_cm0[128], tg_cm1[128];
    threadgroup int    tg_gr[32], tg_gb[32];

    if (k == 0u) {
        uint p = 0u;
        for (uint ct = 0u; ct < up.cols_tile; ++ct) {
            tg_off0[ct] = p;
            uint l0 = (p < row_len) ? rdc7_msl_half_len(row_in[p]) : 0u;
            p = (p + l0 <= row_len) ? (p + l0) : row_len;
            tg_off1[ct] = p;
            uint l1 = (p < row_len) ? rdc7_msl_half_len(row_in[p]) : 0u;
            p = (p + l1 <= row_len) ? (p + l1) : row_len;
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint ct = 0u; ct < up.cols_tile; ++ct) {
        int glo0, gmid0, ghi0, dc0, glo1, gmid1, ghi1, dc1;
        uchar bm0, cm0, bm1, cm1;
        uint o0 = tg_off0[ct], o1 = tg_off1[ct];
        rdc7_msl_unpack_lane(row_in + o0, (o0 < row_len) ? (row_len - o0) : 0u, k, imin_gather, glo0, gmid0, ghi0, dc0, bm0, cm0);
        rdc7_msl_unpack_lane(row_in + o1, (o1 < row_len) ? (row_len - o1) : 0u, k, imin_gather, glo1, gmid1, ghi1, dc1, bm1, cm1);

        tg_gr[k] = gmid0;
        tg_gb[k] = gmid1;
        threadgroup_barrier(mem_flags::mem_threadgroup);

        int hb0 = (ghi0 - glo0) >> 1;
        if (bm0 >= 1u && bm0 <= 2u && hb0 >= 8) {
            int vp = (tg_gb[k] + tg_gb[min(k + 1u, 31u)] + 1) >> 1;
            int hp = (tg_gr[k > 0u ? (k - 1u) : 0u] + 2 * tg_gr[k] + tg_gr[min(k + 1u, 31u)] + 2) >> 2;
            int tgt = (abs(vp - tg_gr[k]) <= hb0 + 120) ? ((vp + hp + 1) >> 1) : hp;
            gmid0 = clamp(tgt, glo0, ghi0);
        }
        int hb1 = (ghi1 - glo1) >> 1;
        if (bm1 >= 1u && bm1 <= 2u && hb1 >= 8) {
            int vp = (tg_gr[k > 0u ? (k - 1u) : 0u] + tg_gr[k] + 1) >> 1;
            int hp = (tg_gb[k > 0u ? (k - 1u) : 0u] + 2 * tg_gb[k] + tg_gb[min(k + 1u, 31u)] + 2) >> 2;
            int tgt = (abs(vp - tg_gb[k]) <= hb1 + 120) ? ((vp + hp + 1) >> 1) : hp;
            gmid1 = clamp(tgt, glo1, ghi1);
        }

        d0[ct * 64u + k * 2u + 0u] = ushort(short(dc0));
        d0[ct * 64u + k * 2u + 1u] = ushort(gmid0);
        d1[ct * 64u + k * 2u + 0u] = ushort(gmid1);
        d1[ct * 64u + k * 2u + 1u] = ushort(short(dc1));

        if (k == 0u) {
            tg_g0_L[ct]  = ushort(gmid0); tg_g1_L[ct]  = ushort(gmid1);
            tg_dc0_L[ct] = short(dc0);    tg_dc1_L[ct] = short(dc1);
            tg_bm0[ct]   = bm0;           tg_bm1[ct]   = bm1;
            tg_cm0[ct]   = cm0;           tg_cm1[ct]   = cm1;
        }
        if (k == 31u) {
            tg_g0_R[ct]  = ushort(gmid0); tg_g1_R[ct]  = ushort(gmid1);
            tg_dc0_R[ct] = short(dc0);    tg_dc1_R[ct] = short(dc1);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    if (k == 0u) {
        for (uint ct = 0u; ct < up.cols_tile; ++ct) {
            if (tg_bm0[ct] == 0u) {
                int g_cur  = int(tg_g0_L[ct]);
                int g_L_nb = (ct > 0u) ? int(tg_g0_R[ct - 1u]) : g_cur;
                int g_R_nb = (ct + 1u < up.cols_tile) ? int(tg_g0_L[ct + 1u]) : g_cur;
                bool smL = (ct > 0u && abs(g_L_nb - g_cur) <= 320);
                bool smR = (ct + 1u < up.cols_tile && abs(g_R_nb - g_cur) <= 320);
                if (smL || smR) {
                    int eL = smL ? ((g_L_nb + g_cur + 1) >> 1) : g_cur;
                    int eR = smR ? ((g_R_nb + g_cur + 1) >> 1) : g_cur;
                    tg_g0_sm[ct] = 1u;
                    tg_g0_eL[ct] = ushort(eL);
                    tg_g0_eR[ct] = ushort(eR);
                    tg_g0_L[ct]  = ushort(clamp(eL + (((g_cur - eL) * 1 + 16) >> 5), 0, 32768));
                    tg_g0_R[ct]  = ushort(clamp(g_cur + (((eR - g_cur) * 31 + 16) >> 5), 0, 32768));
                } else {
                    tg_g0_sm[ct] = 0u;
                }
            } else {
                tg_g0_sm[ct] = 0u;
            }
            if (tg_bm1[ct] == 0u) {
                int g_cur  = int(tg_g1_L[ct]);
                int g_L_nb = (ct > 0u) ? int(tg_g1_R[ct - 1u]) : g_cur;
                int g_R_nb = (ct + 1u < up.cols_tile) ? int(tg_g1_L[ct + 1u]) : g_cur;
                bool smL = (ct > 0u && abs(g_L_nb - g_cur) <= 320);
                bool smR = (ct + 1u < up.cols_tile && abs(g_R_nb - g_cur) <= 320);
                if (smL || smR) {
                    int eL = smL ? ((g_L_nb + g_cur + 1) >> 1) : g_cur;
                    int eR = smR ? ((g_R_nb + g_cur + 1) >> 1) : g_cur;
                    tg_g1_sm[ct] = 1u;
                    tg_g1_eL[ct] = ushort(eL);
                    tg_g1_eR[ct] = ushort(eR);
                    tg_g1_L[ct]  = ushort(clamp(eL + (((g_cur - eL) * 1 + 16) >> 5), 0, 32768));
                    tg_g1_R[ct]  = ushort(clamp(g_cur + (((eR - g_cur) * 31 + 16) >> 5), 0, 32768));
                } else {
                    tg_g1_sm[ct] = 0u;
                }
            } else {
                tg_g1_sm[ct] = 0u;
            }
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint ct = 0u; ct < up.cols_tile; ++ct) {
        int dc0 = int(short(d0[ct * 64u + k * 2u + 0u]));
        int g0  = int(d0[ct * 64u + k * 2u + 1u]);
        int g1  = int(d1[ct * 64u + k * 2u + 0u]);
        int dc1 = int(short(d1[ct * 64u + k * 2u + 1u]));

        if (tg_g0_sm[ct] != 0u) {
            int g_cur = g0;
            int eL = int(tg_g0_eL[ct]), eR = int(tg_g0_eR[ct]);
            if (k < 16u) g0 = clamp(eL + (((g_cur - eL) * (2 * int(k) + 1) + 16) >> 5), 0, 32768);
            else         g0 = clamp(g_cur + (((eR - g_cur) * (2 * (int(k) - 16) + 1) + 16) >> 5), 0, 32768);
        }
        if (tg_g1_sm[ct] != 0u) {
            int g_cur = g1;
            int eL = int(tg_g1_eL[ct]), eR = int(tg_g1_eR[ct]);
            if (k < 16u) g1 = clamp(eL + (((g_cur - eL) * (2 * int(k) + 1) + 16) >> 5), 0, 32768);
            else         g1 = clamp(g_cur + (((eR - g_cur) * (2 * (int(k) - 16) + 1) + 16) >> 5), 0, 32768);
        }

        tg_gr[k] = g0;
        tg_gb[k] = g1;
        threadgroup_barrier(mem_flags::mem_threadgroup);

        int g0_prev = (k > 0u)  ? tg_gr[k - 1u] : ((ct > 0u) ? int(tg_g0_R[ct - 1u]) : g0);
        int g1_next = (k < 31u) ? tg_gb[k + 1u] : ((ct + 1u < up.cols_tile) ? int(tg_g1_L[ct + 1u]) : g1);
        int ga0 = (g0_prev + g0 + 1) >> 1;
        int ga1 = (g1 + g1_next + 1) >> 1;

        if (tg_cm0[ct] == 0u) {
            int dc_cur = int(tg_dc0_L[ct]);
            bool smL = (ct > 0u && abs(int(tg_dc0_R[ct - 1u]) - dc_cur) <= 48);
            bool smR = (ct + 1u < up.cols_tile && abs(int(tg_dc0_L[ct + 1u]) - dc_cur) <= 48);
            if (smL || smR) {
                int eL = smL ? ((int(tg_dc0_R[ct - 1u]) + dc_cur) >> 1) : dc_cur;
                int eR = smR ? ((int(tg_dc0_L[ct + 1u]) + dc_cur) >> 1) : dc_cur;
                if (k < 16u) dc0 = eL + (((dc_cur - eL) * (2 * int(k) + 1)) >> 5);
                else         dc0 = dc_cur + (((eR - dc_cur) * (2 * (int(k) - 16) + 1)) >> 5);
            }
        }
        if (tg_cm1[ct] == 0u) {
            int dc_cur = int(tg_dc1_L[ct]);
            bool smL = (ct > 0u && abs(int(tg_dc1_R[ct - 1u]) - dc_cur) <= 48);
            bool smR = (ct + 1u < up.cols_tile && abs(int(tg_dc1_L[ct + 1u]) - dc_cur) <= 48);
            if (smL || smR) {
                int eL = smL ? ((int(tg_dc1_R[ct - 1u]) + dc_cur) >> 1) : dc_cur;
                int eR = smR ? ((int(tg_dc1_L[ct + 1u]) + dc_cur) >> 1) : dc_cur;
                if (k < 16u) dc1 = eL + (((dc_cur - eL) * (2 * int(k) + 1)) >> 5);
                else         dc1 = dc_cur + (((eR - dc_cur) * (2 * (int(k) - 16) + 1)) >> 5);
            }
        }

        int ax0 = clamp(ga0 + dc0 * 8, 0, 32768);
        int ax1 = clamp(ga1 + dc1 * 8, 0, 32768);
        d0[ct * 64u + k * 2u + 0u] = inv_compand[uint(ax0)];
        d0[ct * 64u + k * 2u + 1u] = inv_compand[uint(g0)];
        d1[ct * 64u + k * 2u + 0u] = inv_compand[uint(g1)];
        d1[ct * 64u + k * 2u + 1u] = inv_compand[uint(ax1)];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
}
)MSL";

struct MetalLutCacheEntry {
    std::string    path;
    time_t         mtime = 0;
    uint32_t       size  = 0;
    id<MTLTexture> tex   = nil;
};

struct GpuBayerLruSlot {
    id<MTLBuffer> buf      = nil;
    size_t        cap      = 0;
    uint64_t      key      = 0;
    uint64_t      last_use = 0;
    uint32_t      width    = 0;
    uint32_t      height   = 0;
};

struct MetalContext {
    id<MTLDevice>               device                 = nil;
    id<MTLCommandQueue>         queue                  = nil;
    id<MTLComputePipelineState> pso_f32                = nil;
    id<MTLComputePipelineState> pso_u8                 = nil;
    id<MTLComputePipelineState> pso_unpack_raw16       = nil;
    id<MTLComputePipelineState> pso_unpack_rdc6        = nil;
    id<MTLComputePipelineState> pso_unpack_rdc5        = nil;
    id<MTLComputePipelineState> pso_unpack_rdc4_sum    = nil;
    id<MTLComputePipelineState> pso_unpack_rdc4_bilat  = nil;
    id<MTLComputePipelineState> pso_unpack_rdc7        = nil;
    id<MTLBuffer>               inv_compand_buf        = nil;
    id<MTLBuffer>               imin_gather_buf        = nil;
    id<MTLSamplerState>         lut_sampler            = nil;
    id<MTLTexture>              dummy_lut_tex          = nil;
    bool                        ok                     = false;

    static constexpr int        kNumBayerSlots         = 12;
    mutable std::mutex          bayer_cache_mu;
    mutable GpuBayerLruSlot     bayer_slots[kNumBayerSlots];
    mutable uint64_t            inflight_keys[8]       = {0};
    mutable uint64_t            bayer_use_clock        = 0;

    MetalContext() {
        @autoreleasepool {
            device = MTLCreateSystemDefaultDevice();
            if (!device) return;
            queue = [device newCommandQueue];
            if (!queue) return;

            NSError *err = nil;
            MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
            NSString *src = [NSString stringWithUTF8String:kMetalShaderSrc];
            id<MTLLibrary> lib = [device newLibraryWithSource:src options:opts error:&err];
            if (!lib) return;

            auto make_pso = [&](NSString *name) -> id<MTLComputePipelineState> {
                id<MTLFunction> fn = [lib newFunctionWithName:name];
                if (!fn) return nil;
                NSError *perr = nil;
                return [device newComputePipelineStateWithFunction:fn error:&perr];
            };

            pso_f32               = make_pso(@"sraw_debayer_f32");
            pso_u8                = make_pso(@"sraw_debayer_u8");
            pso_unpack_raw16      = make_pso(@"sraw_unpack_raw16");
            pso_unpack_rdc6       = make_pso(@"sraw_unpack_rdc6");
            pso_unpack_rdc5       = make_pso(@"sraw_unpack_rdc5");
            pso_unpack_rdc4_sum   = make_pso(@"sraw_unpack_rdc4_sum");
            pso_unpack_rdc4_bilat = make_pso(@"sraw_unpack_rdc4_bilateral");
            pso_unpack_rdc7       = make_pso(@"sraw_unpack_rdc7");
            if (!pso_f32 || !pso_u8 || !pso_unpack_raw16 || !pso_unpack_rdc6 ||
                !pso_unpack_rdc5 || !pso_unpack_rdc4_sum || !pso_unpack_rdc4_bilat || !pso_unpack_rdc7) {
                return;
            }

            const sraw::RdcTables &rt = sraw::rdc_tables();
            inv_compand_buf = [device newBufferWithBytes:rt.inv_compand_u16
                                                  length:sizeof(rt.inv_compand_u16)
                                                 options:MTLResourceStorageModeShared];
            imin_gather_buf = [device newBufferWithBytes:rt.imin_gather
                                                  length:sizeof(rt.imin_gather)
                                                 options:MTLResourceStorageModeShared];
            if (!inv_compand_buf || !imin_gather_buf) return;

            MTLSamplerDescriptor *sdesc = [[MTLSamplerDescriptor alloc] init];
            sdesc.minFilter = MTLSamplerMinMagFilterLinear;
            sdesc.magFilter = MTLSamplerMinMagFilterLinear;
            sdesc.sAddressMode = MTLSamplerAddressModeClampToEdge;
            sdesc.tAddressMode = MTLSamplerAddressModeClampToEdge;
            sdesc.rAddressMode = MTLSamplerAddressModeClampToEdge;
            sdesc.normalizedCoordinates = YES;
            lut_sampler = [device newSamplerStateWithDescriptor:sdesc];

            MTLTextureDescriptor *tdesc = [[MTLTextureDescriptor alloc] init];
            tdesc.textureType = MTLTextureType3D;
            tdesc.pixelFormat = MTLPixelFormatRGBA16Float;
            tdesc.width       = 2;
            tdesc.height      = 2;
            tdesc.depth       = 2;
            tdesc.usage       = MTLTextureUsageShaderRead;
            dummy_lut_tex = [device newTextureWithDescriptor:tdesc];
            if (dummy_lut_tex) {
                uint16_t zeros[2 * 2 * 2 * 4] = {0};
                [dummy_lut_tex replaceRegion:MTLRegionMake3D(0, 0, 0, 2, 2, 2)
                                 mipmapLevel:0
                                       slice:0
                                   withBytes:zeros
                                 bytesPerRow:2 * 8
                               bytesPerImage:2 * 2 * 8];
            }

            ok = (lut_sampler != nil && dummy_lut_tex != nil);
        }
    }
};

static const MetalContext &metal_ctx() {
    static const MetalContext kCtx;
    return kCtx;
}

static id<MTLTexture> get_or_create_metal_lut_texture(
    const MetalContext &ctx,
    const sraw::CubeLut3D &lut)
{
    if (!ctx.ok || !lut.valid || lut.size < 2U) return nil;

    static std::mutex s_lut_mu;
    static std::vector<MetalLutCacheEntry> s_lut_tex_cache;

    {
        std::lock_guard<std::mutex> lk(s_lut_mu);
        for (const auto &e : s_lut_tex_cache) {
            if (e.path == lut.path && e.mtime == lut.mtime && e.size == lut.size && e.tex != nil) {
                return e.tex;
            }
        }
    }

    uint32_t n = lut.size;
    MTLTextureDescriptor *tdesc = [[MTLTextureDescriptor alloc] init];
    tdesc.textureType = MTLTextureType3D;
    tdesc.pixelFormat = MTLPixelFormatRGBA16Float;
    tdesc.width       = n;
    tdesc.height      = n;
    tdesc.depth       = n;
    tdesc.usage       = MTLTextureUsageShaderRead;

    id<MTLTexture> tex = [ctx.device newTextureWithDescriptor:tdesc];
    if (!tex) return nil;

    std::vector<uint16_t> fp16_data(lut.rgba.size());
    for (size_t i = 0; i < lut.rgba.size(); ++i) {
        fp16_data[i] = float32_to_fp16_bits(lut.rgba[i]);
    }

    [tex replaceRegion:MTLRegionMake3D(0, 0, 0, n, n, n)
           mipmapLevel:0
                 slice:0
             withBytes:fp16_data.data()
           bytesPerRow:static_cast<NSUInteger>(n) * 8U
         bytesPerImage:static_cast<NSUInteger>(n) * static_cast<NSUInteger>(n) * 8U];

    {
        std::lock_guard<std::mutex> lk(s_lut_mu);
        if (s_lut_tex_cache.size() >= 12U) s_lut_tex_cache.erase(s_lut_tex_cache.begin());
        s_lut_tex_cache.push_back({lut.path, lut.mtime, lut.size, tex});
    }
    return tex;
}

struct ThreadGpuBuffers {
    id<MTLBuffer> comp_buf     = nil;
    size_t        comp_cap     = 0;
    id<MTLBuffer> rdc4_sum_buf = nil;
    size_t        rdc4_sum_cap = 0;
    id<MTLBuffer> src_buf      = nil;
    size_t        src_cap      = 0;
    id<MTLBuffer> dst_buf      = nil;
    size_t        dst_cap      = 0;
};

static bool encode_metal_unpack_commands(
    const MetalContext &ctx,
    id<MTLCommandBuffer> cmd,
    id<MTLBuffer> comp_buf,
    uint32_t payload_len,
    uint32_t width,
    uint32_t height,
    uint32_t raw_fmt,
    id<MTLBuffer> out_bayer_buf,
    ThreadGpuBuffers &tls)
{
    if ((width & 1U) != 0U || (height & 1U) != 0U) return false;
    uint32_t rows_half = height / 2U;
    uint32_t cols_tile = width / 64U;

    SrawUnpackParams up{};
    up.width       = width;
    up.height      = height;
    up.rows_half   = rows_half;
    up.cols_tile   = cols_tile;
    up.payload_len = payload_len;
    up.raw_fmt     = raw_fmt;

    if (raw_fmt == 7U) {
        const uint8_t *pay = static_cast<const uint8_t *>([comp_buf contents]);
        if (!sraw::validate_rdc7_header(pay, payload_len, width, height)) return false;
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx.pso_unpack_rdc7];
        [enc setBuffer:comp_buf offset:0 atIndex:0];
        [enc setBuffer:out_bayer_buf offset:0 atIndex:1];
        [enc setBytes:&up length:sizeof(up) atIndex:2];
        [enc setBuffer:ctx.inv_compand_buf offset:0 atIndex:3];
        [enc setBuffer:ctx.imin_gather_buf offset:0 atIndex:4];
        [enc dispatchThreadgroups:MTLSizeMake(rows_half, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        return true;
    }

    if (raw_fmt == 6U) {
        if ((width % 64U) != 0U || payload_len < static_cast<size_t>(width) * height) return false;
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx.pso_unpack_rdc6];
        [enc setBuffer:comp_buf offset:0 atIndex:0];
        [enc setBuffer:out_bayer_buf offset:0 atIndex:1];
        [enc setBytes:&up length:sizeof(up) atIndex:2];
        [enc setBuffer:ctx.inv_compand_buf offset:0 atIndex:3];
        [enc setBuffer:ctx.imin_gather_buf offset:0 atIndex:4];
        [enc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        [enc endEncoding];
        return true;
    }

    if (raw_fmt == 5U) {
        if ((width % 64U) != 0U || payload_len < static_cast<size_t>(rows_half) * cols_tile * 64U) return false;
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx.pso_unpack_rdc5];
        [enc setBuffer:comp_buf offset:0 atIndex:0];
        [enc setBuffer:out_bayer_buf offset:0 atIndex:1];
        [enc setBytes:&up length:sizeof(up) atIndex:2];
        [enc setBuffer:ctx.inv_compand_buf offset:0 atIndex:3];
        [enc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        [enc endEncoding];
        return true;
    }

    if (raw_fmt == 4U) {
        if ((width % 64U) != 0U || payload_len < static_cast<size_t>(rows_half) * cols_tile * 60U) return false;
        size_t sum_bytes = static_cast<size_t>(rows_half) * cols_tile * 2U * 16U;
        if (!tls.rdc4_sum_buf || tls.rdc4_sum_cap < sum_bytes) {
            size_t alloc_sz = std::max<size_t>(sum_bytes, 1424U * 67U * 2U * 16U);
            tls.rdc4_sum_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModePrivate];
            if (!tls.rdc4_sum_buf) { tls.rdc4_sum_cap = 0; return false; }
            tls.rdc4_sum_cap = alloc_sz;
        }
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx.pso_unpack_rdc4_sum];
        [enc setBuffer:comp_buf offset:0 atIndex:0];
        [enc setBuffer:tls.rdc4_sum_buf offset:0 atIndex:1];
        [enc setBytes:&up length:sizeof(up) atIndex:2];
        [enc setBuffer:ctx.imin_gather_buf offset:0 atIndex:3];
        [enc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];

        [enc setComputePipelineState:ctx.pso_unpack_rdc4_bilat];
        [enc setBuffer:comp_buf offset:0 atIndex:0];
        [enc setBuffer:tls.rdc4_sum_buf offset:0 atIndex:1];
        [enc setBuffer:out_bayer_buf offset:0 atIndex:2];
        [enc setBytes:&up length:sizeof(up) atIndex:3];
        [enc setBuffer:ctx.inv_compand_buf offset:0 atIndex:4];
        [enc setBuffer:ctx.imin_gather_buf offset:0 atIndex:5];
        [enc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        [enc endEncoding];
        return true;
    }

    if (raw_fmt >= 13U && raw_fmt <= 16U) {
        if (payload_len < static_cast<size_t>(width) * height * 2U) return false;
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx.pso_unpack_raw16];
        [enc setBuffer:comp_buf offset:0 atIndex:0];
        [enc setBuffer:out_bayer_buf offset:0 atIndex:1];
        [enc setBytes:&up length:sizeof(up) atIndex:2];
        [enc dispatchThreads:MTLSizeMake(width / 2U, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
        [enc endEncoding];
        return true;
    }
    return false;
}

static bool encode_and_run_metal_debayer(
    const MetalContext &ctx,
    id<MTLCommandBuffer> opt_existing_cmd,
    id<MTLBuffer> bayer_buf,
    uint32_t src_stride,
    uint32_t act_w,
    uint32_t act_h,
    uint32_t black_level,
    uint32_t white_level,
    uint32_t wb_kelvin,
    sraw::ColorOutputMode default_color_mode,
    uint8_t *dst_base,
    int32_t dst_row_bytes,
    uint32_t dst_w,
    uint32_t dst_h,
    bool is_float32,
    bool bottom_up,
    bool wb_premultiplied,
    const sraw::RawDecodeSettings *settings,
    bool force_linear_709,
    uint32_t clip_iso,
    ThreadGpuBuffers &tls)
{
    sraw::ColorOutputMode eff_cmode = default_color_mode;
    float rg = 1.0f, gg = 1.0f, bg = 1.0f, exp_gain = 1.0f, hl_rec = 1.0f, contrast = 0.0f, saturation = 0.0f, mtx[9];
    sraw::resolve_raw_color_params(wb_kelvin, wb_premultiplied, default_color_mode, force_linear_709, settings,
                                   eff_cmode, rg, gg, bg, exp_gain, hl_rec, mtx, clip_iso, &contrast, &saturation);

    std::shared_ptr<const sraw::CubeLut3D> lut3d = sraw::get_cached_cube_lut(settings);
    id<MTLTexture> lut_tex = ctx.dummy_lut_tex;
    bool lut_active = false;
    if (lut3d && lut3d->valid) {
        id<MTLTexture> real_tex = get_or_create_metal_lut_texture(ctx, *lut3d);
        if (real_tex != nil) {
            lut_tex = real_tex;
            lut_active = true;
        }
    }

    const size_t px_bytes = is_float32 ? 16U : 4U;
    const size_t packed_row_bytes = static_cast<size_t>(dst_w) * px_bytes;
    const size_t dst_bytes = packed_row_bytes * dst_h;
    const size_t page_sz = static_cast<size_t>(::getpagesize());

    // Zero-copy Apple Silicon Unified Memory output mapping (eliminates 192.1 MB CPU memcpy per 4.2K 32f frame!)
    id<MTLBuffer> out_mtl_buf = nil;
    size_t out_mtl_offset = 0U;
    uint32_t dst_stride_px = dst_w;
    bool zero_copy = false;
    if (dst_row_bytes > 0 &&
        static_cast<size_t>(dst_row_bytes) >= packed_row_bytes &&
        (static_cast<size_t>(dst_row_bytes) % px_bytes) == 0U) {
        uintptr_t addr = reinterpret_cast<uintptr_t>(dst_base);
        size_t page_off = addr & (page_sz - 1U);
        if ((page_off % px_bytes) == 0U) {
            size_t span_bytes = static_cast<size_t>(dst_h - 1U) * static_cast<size_t>(dst_row_bytes) + packed_row_bytes;
            size_t total_span = page_off + span_bytes;
            size_t aligned_bytes = (total_span + page_sz - 1U) & ~(page_sz - 1U);
            size_t msz = (page_off == 0U) ? ::malloc_size(dst_base) : 0U;
            if ((page_off == 0U && aligned_bytes == span_bytes) || (msz >= aligned_bytes)) {
                void *page_ptr = reinterpret_cast<void *>(addr - page_off);
                out_mtl_buf = [ctx.device newBufferWithBytesNoCopy:page_ptr
                                                            length:aligned_bytes
                                                           options:MTLResourceStorageModeShared
                                                       deallocator:nil];
                if (out_mtl_buf != nil) {
                    out_mtl_offset = page_off;
                    dst_stride_px = static_cast<uint32_t>(static_cast<size_t>(dst_row_bytes) / px_bytes);
                    zero_copy = true;
                }
            }
        }
    }

    if (!zero_copy) {
        if (tls.dst_cap < dst_bytes || !tls.dst_buf) {
            size_t alloc_sz = std::max<size_t>(dst_bytes, 4240U * 2832U * 16U);
            tls.dst_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.dst_buf) { tls.dst_cap = 0; return false; }
            tls.dst_cap = alloc_sz;
        }
        out_mtl_buf = tls.dst_buf;
    }

    SrawGpuParams p{};
    p.src_stride    = src_stride;
    p.act_w         = act_w;
    p.act_h         = act_h;
    p.dst_w         = dst_w;
    p.dst_h         = dst_h;
    p.dst_stride_px = dst_stride_px;
    p.color_mode    = static_cast<uint32_t>(eff_cmode);
    bool full_res   = (dst_w == act_w && dst_h == act_h);
    bool quarter_aa = (!full_res && (dst_w * 3U <= act_w) && (dst_h * 3U <= act_h));
    p.flags         = (is_float32 ? 1U : 0U) |
                      (bottom_up ? 2U : 0U) |
                      (full_res ? 4U : 0U) |
                      (lut_active ? 8U : 0U) |
                      (wb_premultiplied ? 16U : 0U) |
                      (quarter_aa ? 32U : 0U);
    p.black_level   = static_cast<float>(black_level);
    p.inv_range     = 1.0f / std::max(1.0f, static_cast<float>(white_level) - static_cast<float>(black_level));
    p.rg            = rg;
    p.gg            = gg;
    p.bg            = bg;
    p.exp_gain      = exp_gain;
    p.hl_rec        = hl_rec;
    p.lut_mix       = (lut_active && settings) ? std::clamp(settings->lut_intensity, 0.0f, 1.0f) : 0.0f;
    p.m00 = mtx[0]; p.m01 = mtx[1]; p.m02 = mtx[2];
    p.m10 = mtx[3]; p.m11 = mtx[4]; p.m12 = mtx[5];
    p.m20 = mtx[6]; p.m21 = mtx[7]; p.m22 = mtx[8];
    p.contrast   = contrast;
    p.saturation = saturation;

    if (lut_active) {
        float nf = static_cast<float>(lut3d->size);
        p.lut_scale = (nf - 1.0f) / nf;
        p.lut_bias  = 0.5f / nf;
        p.lut_dmin0 = lut3d->domain_min[0];
        p.lut_dmin1 = lut3d->domain_min[1];
        p.lut_dmin2 = lut3d->domain_min[2];
        auto inv_span = [](float lo, float hi) -> float {
            float s = hi - lo;
            return (std::fabs(s) > 1e-6f) ? (1.0f / s) : 1.0f;
        };
        p.lut_dinv0 = inv_span(lut3d->domain_min[0], lut3d->domain_max[0]);
        p.lut_dinv1 = inv_span(lut3d->domain_min[1], lut3d->domain_max[1]);
        p.lut_dinv2 = inv_span(lut3d->domain_min[2], lut3d->domain_max[2]);
    }

    id<MTLCommandBuffer> cmd = opt_existing_cmd ? opt_existing_cmd : [ctx.queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    if (!cmd || !enc) return false;

    id<MTLComputePipelineState> pso = is_float32 ? ctx.pso_f32 : ctx.pso_u8;
    [enc setComputePipelineState:pso];
    [enc setBuffer:bayer_buf offset:0 atIndex:0];
    [enc setBuffer:out_mtl_buf offset:out_mtl_offset atIndex:1];
    [enc setBytes:&p length:sizeof(p) atIndex:2];
    [enc setTexture:lut_tex atIndex:0];
    [enc setSamplerState:ctx.lut_sampler atIndex:0];

    [enc dispatchThreads:MTLSizeMake(dst_w, dst_h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if ([cmd status] != MTLCommandBufferStatusCompleted) return false;

    if (!zero_copy) {
        const uint8_t *gpu_out = static_cast<const uint8_t *>([tls.dst_buf contents]);
        if (dst_bytes >= (4U << 20) && dst_h >= 16U) {
            const uint32_t kStrips = 8U;
            const uint32_t rows_per = (dst_h + kStrips - 1U) / kStrips;
            dispatch_apply(kStrips, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t si) {
                uint32_t r0 = static_cast<uint32_t>(si) * rows_per;
                if (r0 >= dst_h) return;
                uint32_t r1 = std::min<uint32_t>(dst_h, r0 + rows_per);
                if (dst_row_bytes == static_cast<int32_t>(packed_row_bytes)) {
                    std::memcpy(dst_base + static_cast<size_t>(r0) * packed_row_bytes,
                                gpu_out + static_cast<size_t>(r0) * packed_row_bytes,
                                static_cast<size_t>(r1 - r0) * packed_row_bytes);
                } else {
                    for (uint32_t r = r0; r < r1; ++r) {
                        std::memcpy(dst_base + static_cast<int64_t>(r) * dst_row_bytes,
                                    gpu_out + static_cast<size_t>(r) * packed_row_bytes,
                                    packed_row_bytes);
                    }
                }
            });
        } else if (dst_row_bytes == static_cast<int32_t>(packed_row_bytes)) {
            std::memcpy(dst_base, gpu_out, dst_bytes);
        } else {
            for (uint32_t r = 0; r < dst_h; ++r) {
                std::memcpy(dst_base + static_cast<int64_t>(r) * dst_row_bytes,
                            gpu_out + static_cast<size_t>(r) * packed_row_bytes,
                            packed_row_bytes);
            }
        }
    }
    return true;
}

static NSImage *make_nsimage_from_bgra8(const uint8_t *bgra, int w, int h) {
    if (!bgra || w <= 0 || h <= 0) return nil;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, bgra, static_cast<CFIndex>(w) * h * 4);
    if (!data) {
        CGColorSpaceRelease(cs);
        return nil;
    }
    CGDataProviderRef prov = CGDataProviderCreateWithCFData(data);
    CGImageRef cg = CGImageCreate(
        static_cast<size_t>(w),
        static_cast<size_t>(h),
        8,
        32,
        static_cast<size_t>(w) * 4U,
        cs,
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst),
        prov,
        nullptr,
        false,
        kCGRenderingIntentDefault);
    CGDataProviderRelease(prov);
    CFRelease(data);
    CGColorSpaceRelease(cs);
    if (!cg) return nil;
    NSImage *img = [[NSImage alloc] initWithCGImage:cg size:NSMakeSize(w, h)];
    CGImageRelease(cg);
    return img;
}

// Render high-contrast RGB-tinted Phosphor Broadcast Waveform Scope (368 x 252 BGRA8)
static void render_rgb_waveform_bgra8(
    const uint8_t *preview_bgra,
    int prev_w,
    int prev_h,
    bool is_slog3,
    uint8_t *scope_bgra,
    int scope_w,
    int scope_h)
{
    if (!preview_bgra || !scope_bgra || scope_w < 64 || scope_h < 64) return;

    // 1. Dark broadcast background (11, 13, 18)
    for (int i = 0; i < scope_w * scope_h; ++i) {
        scope_bgra[i * 4 + 0] = 18;
        scope_bgra[i * 4 + 1] = 13;
        scope_bgra[i * 4 + 2] = 11;
        scope_bgra[i * 4 + 3] = 255;
    }

    const int pad_l = 12;
    const int pad_r = 12;
    const int pad_t = 16;
    const int pad_b = 16;
    const int trace_w = scope_w - pad_l - pad_r;
    const int trace_h = scope_h - pad_t - pad_b;
    if (trace_w < 16 || trace_h < 16) return;

    // 2. Dotted IRE graticules (0, 25, 50, 75, 100%, plus S-Log3 41% & 94% guides)
    auto draw_grat = [&](int ire, uint8_t r, uint8_t g, uint8_t b, int step) {
        int y = pad_t + (trace_h - 1) - (ire * (trace_h - 1)) / 100;
        if (y < 0 || y >= scope_h) return;
        for (int x = pad_l; x < pad_l + trace_w; x += step) {
            uint8_t *px = scope_bgra + (y * scope_w + x) * 4;
            px[0] = b; px[1] = g; px[2] = r;
        }
    };
    draw_grat(0,   58, 64, 74, 2);
    draw_grat(25,  46, 52, 60, 4);
    draw_grat(50,  58, 64, 74, 3);
    draw_grat(75,  46, 52, 60, 4);
    draw_grat(100, 145, 55, 55, 2);
    if (is_slog3) {
        draw_grat(41, 45, 130, 65, 3);  // S-Log3 18% middle gray
        draw_grat(94, 155, 120, 35, 3); // S-Log3 white clip
    }

    // 3. Accumulate RGB phosphor density per (trace_x, level_y)
    std::vector<uint16_t> hist_r(static_cast<size_t>(trace_w) * trace_h, 0);
    std::vector<uint16_t> hist_g(static_cast<size_t>(trace_w) * trace_h, 0);
    std::vector<uint16_t> hist_b(static_cast<size_t>(trace_w) * trace_h, 0);

    for (int sy = 0; sy < prev_h; ++sy) {
        const uint8_t *srow = preview_bgra + static_cast<size_t>(sy) * prev_w * 4U;
        for (int sx = 0; sx < prev_w; ++sx) {
            int tx = (sx * trace_w) / prev_w;
            if (tx >= trace_w) tx = trace_w - 1;
            uint8_t vb = srow[sx * 4 + 0];
            uint8_t vg = srow[sx * 4 + 1];
            uint8_t vr = srow[sx * 4 + 2];

            int yr = (trace_h - 1) - (static_cast<int>(vr) * (trace_h - 1)) / 255;
            int yg = (trace_h - 1) - (static_cast<int>(vg) * (trace_h - 1)) / 255;
            int yb = (trace_h - 1) - (static_cast<int>(vb) * (trace_h - 1)) / 255;

            uint16_t &cr = hist_r[static_cast<size_t>(yr) * trace_w + tx];
            uint16_t &cg = hist_g[static_cast<size_t>(yg) * trace_w + tx];
            uint16_t &cb = hist_b[static_cast<size_t>(yb) * trace_w + tx];
            if (cr < 60000U) ++cr;
            if (cg < 60000U) ++cg;
            if (cb < 60000U) ++cb;
        }
    }

    // 4. Composite additive phosphor glow into scope_bgra
    const float gain = 260.0f / std::max(16.0f, static_cast<float>(prev_h) * 0.22f);
    for (int ty = 0; ty < trace_h; ++ty) {
        uint8_t *drow = scope_bgra + ((pad_t + ty) * scope_w + pad_l) * 4;
        for (int tx = 0; tx < trace_w; ++tx) {
            size_t idx = static_cast<size_t>(ty) * trace_w + tx;
            uint16_t cr = hist_r[idx];
            uint16_t cg = hist_g[idx];
            uint16_t cb = hist_b[idx];
            if ((cr | cg | cb) == 0U) continue;

            int add_r = static_cast<int>(std::sqrt(static_cast<float>(cr) * gain) * 52.0f);
            int add_g = static_cast<int>(std::sqrt(static_cast<float>(cg) * gain) * 54.0f);
            int add_b = static_cast<int>(std::sqrt(static_cast<float>(cb) * gain) * 52.0f);

            uint8_t *px = drow + tx * 4;
            px[0] = static_cast<uint8_t>(std::min(255, static_cast<int>(px[0]) + add_b));
            px[1] = static_cast<uint8_t>(std::min(255, static_cast<int>(px[1]) + add_g));
            px[2] = static_cast<uint8_t>(std::min(255, static_cast<int>(px[2]) + add_r));
        }
    }
}

static void build_fallback_preview_bayer(
    uint32_t width,
    uint32_t height,
    uint32_t active_w,
    uint32_t active_h,
    uint32_t wb_kelvin,
    bool wb_premultiplied,
    std::vector<uint16_t> &out_bayer)
{
    out_bayer.assign(static_cast<size_t>(width) * height, 512U);
    float rg = 1.0f, gg = 1.0f, bg = 1.0f;
    if (!wb_premultiplied) {
        sraw::compute_wb_gains(static_cast<float>(wb_kelvin), rg, gg, bg);
    }
    for (uint32_t y = 0; y < active_h; ++y) {
        float fy = static_cast<float>(y) / std::max(1U, active_h);
        for (uint32_t x = 0; x < active_w; ++x) {
            float fx = static_cast<float>(x) / std::max(1U, active_w);
            float r_s = 0.18f, g_s = 0.18f, b_s = 0.18f;
            if (fy < 0.58f) {
                int band = std::min(5, static_cast<int>(fx * 6.0f));
                switch (band) {
                    case 0: r_s = 0.78f; g_s = 0.78f; b_s = 0.78f; break;
                    case 1: r_s = 0.78f; g_s = 0.68f; b_s = 0.08f; break;
                    case 2: r_s = 0.08f; g_s = 0.70f; b_s = 0.75f; break;
                    case 3: r_s = 0.10f; g_s = 0.68f; b_s = 0.12f; break;
                    case 4: r_s = 0.74f; g_s = 0.12f; b_s = 0.70f; break;
                    default:r_s = 0.80f; g_s = 0.10f; b_s = 0.10f; break;
                }
            } else {
                r_s = g_s = b_s = std::pow(fx, 2.2f) * 1.10f;
            }
            int phase = ((y & 1U) << 1) | (x & 1U);
            float rn = (phase == 0) ? (r_s / rg) : (phase == 3) ? (b_s / bg) : (g_s / gg);
            int32_t dn = 512 + static_cast<int32_t>(std::lround(rn * (65535.0f - 512.0f)));
            out_bayer[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(std::clamp(dn, 512, 65535));
        }
    }
}

} // namespace

// ---------- Objective-C Target Helper for Live 60 FPS Source Settings Modal Window ----------

#ifdef SRAW_CLI_TOOL
#define SrawSettingsDialogTarget SrawCliSettingsDialogTarget
#else
#define SrawSettingsDialogTarget SrawPluginSettingsDialogTarget
#endif

@interface SrawSettingsDialogTarget : NSObject {
@public
    std::string           clipFilePath;
    sraw::ClipInfo        clipInfo;
    sraw::ColorOutputMode autoColorMode;
    int                   clipFd;
    uint32_t              loadedBayerFrame;
    bool                  hasValidBayer;
    std::vector<uint16_t> cachedBayer;
    std::vector<uint8_t>  previewBgra;
    std::vector<uint8_t>  scopeBgra;
    int                   previewW;
    int                   previewH;
    std::string           currentLutPath;
    sraw::RawDecodeSettings initialSettings;
}
@property(nonatomic, assign) NSWindow        *window;
@property(nonatomic, assign) NSImageView     *previewImageView;
@property(nonatomic, assign) NSImageView     *waveformImageView;
@property(nonatomic, assign) NSTextField     *perfBadgeLabel;
@property(nonatomic, assign) NSSlider        *scrubSlider;
@property(nonatomic, assign) NSTextField     *scrubLabel;
@property(nonatomic, assign) NSPopUpButton   *colorPopup;
@property(nonatomic, assign) NSSlider        *expSlider;
@property(nonatomic, assign) NSTextField     *expLabel;
@property(nonatomic, assign) NSButton        *asShotCheck;
@property(nonatomic, assign) NSSlider        *kelvinSlider;
@property(nonatomic, assign) NSTextField     *kelvinLabel;
@property(nonatomic, assign) NSSlider        *tintSlider;
@property(nonatomic, assign) NSTextField     *tintLabel;
@property(nonatomic, assign) NSSlider        *hlSlider;
@property(nonatomic, assign) NSTextField     *hlLabel;
@property(nonatomic, assign) NSButton        *lutCheck;
@property(nonatomic, assign) NSTextField     *lutNameLabel;
@property(nonatomic, assign) NSSlider        *lutMixSlider;
@property(nonatomic, assign) NSTextField     *lutMixLabel;
@property(nonatomic, assign) NSButton        *metalCheck;
@property(nonatomic, assign) uint32_t         asShotKelvin;
@property(nonatomic, assign) NSModalResponse  outcome;
- (void)ensureFrameLoaded:(uint32_t)frameIdx;
- (void)collectCurrentSettings:(sraw::RawDecodeSettings *)outSettings;
- (void)refreshPreviewAndWaveform;
- (void)syncLabelsAndPreview:(BOOL)reloadFrame;
- (void)onControlChanged:(id)sender;
- (void)onScrubChanged:(id)sender;
- (void)onBrowseLut:(id)sender;
- (void)onClearLut:(id)sender;
- (void)onReset:(id)sender;
- (void)onOK:(id)sender;
- (void)onCancel:(id)sender;
@end

@implementation SrawSettingsDialogTarget

- (instancetype)init {
    self = [super init];
    if (self) {
        clipFd           = -1;
        loadedBayerFrame = 0xFFFFFFFFU;
        hasValidBayer    = false;
        previewW         = 640;
        previewH         = 426;
    }
    return self;
}

- (void)dealloc {
    if (clipFd >= 0) {
        ::close(clipFd);
        clipFd = -1;
    }
}

- (void)ensureFrameLoaded:(uint32_t)frameIdx {
    if (hasValidBayer && loadedBayerFrame == frameIdx) return;

    uint32_t w = clipInfo.width ? clipInfo.width : 4288U;
    uint32_t h = clipInfo.height ? clipInfo.height : 2848U;
    uint32_t aw = clipInfo.active_w ? clipInfo.active_w : 4240U;
    uint32_t ah = clipInfo.active_h ? clipInfo.active_h : 2832U;

    bool decoded_ok = false;
    if (!clipFilePath.empty() && !clipInfo.frames.empty()) {
        if (clipFd < 0) {
            clipFd = ::open(clipFilePath.c_str(), O_RDONLY);
        }
        if (clipFd >= 0) {
            uint32_t clamped = std::min<uint32_t>(frameIdx, static_cast<uint32_t>(clipInfo.frames.size() - 1U));
            const sraw::FrameEntry &fe = clipInfo.frames[clamped];
            std::vector<uint8_t> payload(fe.payload_len);
            if (sraw::pread_exact(clipFd, payload.data(), payload.size(), fe.file_offset + clipInfo.frame_hdr_size)) {
                cachedBayer.resize(static_cast<size_t>(w) * h);
                if (sraw::decode_bayer_u16(payload.data(), payload.size(), w, h, clipInfo.raw_fmt, cachedBayer.data())) {
                    decoded_ok = true;
                    loadedBayerFrame = clamped;
                }
            }
        }
    }

    if (!decoded_ok) {
        w = 640U; h = 428U; aw = 640U; ah = 428U;
        clipInfo.width = w; clipInfo.height = h;
        clipInfo.active_w = aw; clipInfo.active_h = ah;
        build_fallback_preview_bayer(w, h, aw, ah, self.asShotKelvin, ((clipInfo.color_hint & 1U) != 0U), cachedBayer);
        loadedBayerFrame = 0U;
    }
    hasValidBayer = true;
}

- (void)collectCurrentSettings:(sraw::RawDecodeSettings *)s {
    if (!s) return;
    *s = initialSettings;
    if (s->magic != sraw::kPrefsMagicSRWP) {
        sraw::init_default_raw_settings(*s, self.asShotKelvin);
    }
    s->version            = 2U;
    s->color_space        = static_cast<uint32_t>([self.colorPopup indexOfSelectedItem]);
    s->exposure_ev        = static_cast<float>([self.expSlider doubleValue]);
    s->use_as_shot_wb     = ([self.asShotCheck state] == NSControlStateValueOn) ? 1U : 0U;
    s->wb_kelvin          = static_cast<float>(std::lround([self.kelvinSlider doubleValue] / 50.0) * 50.0);
    s->wb_tint            = static_cast<float>(std::lround([self.tintSlider doubleValue]));
    s->highlight_recovery = static_cast<float>([self.hlSlider doubleValue]);
    s->use_metal_gpu      = ([self.metalCheck state] == NSControlStateValueOn) ? 1U : 0U;
    s->lut_enabled        = ([self.lutCheck state] == NSControlStateValueOn && !currentLutPath.empty()) ? 1U : 0U;
    s->lut_intensity      = static_cast<float>([self.lutMixSlider doubleValue]);
    s->preview_frame      = self.scrubSlider ? static_cast<uint32_t>(std::lround([self.scrubSlider doubleValue])) : 0U;
    std::memset(s->lut_path, 0, sizeof(s->lut_path));
    if (!currentLutPath.empty()) {
        std::strncpy(s->lut_path, currentLutPath.c_str(), sizeof(s->lut_path) - 1U);
    }
}

- (void)refreshPreviewAndWaveform {
    if (!hasValidBayer || cachedBayer.empty()) return;

    sraw::RawDecodeSettings st{};
    [self collectCurrentSettings:&st];
    if (st.target_iso == 0U && clipInfo.exposure_index >= 50U && clipInfo.exposure_index != clipInfo.iso) {
        st.target_iso = clipInfo.exposure_index;
    }

    uint32_t aw = clipInfo.active_w ? clipInfo.active_w : 4240U;
    uint32_t ah = clipInfo.active_h ? clipInfo.active_h : 2832U;
    previewW = 640;
    previewH = std::max(180, static_cast<int>(((static_cast<uint64_t>(previewW) * ah) / std::max(1U, aw)) & ~1ULL));
    if (previewH > 480) previewH = 480;

    previewBgra.resize(static_cast<size_t>(previewW) * previewH * 4U);
    bool wb_pre = ((clipInfo.color_hint & 1U) != 0U);
    bool want_gpu = (st.use_metal_gpu != 0U && sraw::metal_is_available());

    auto t0 = std::chrono::steady_clock::now();
    bool gpu_ok = false;
    if (want_gpu) {
        gpu_ok = sraw::metal_debayer_to_bgra(
            cachedBayer.data(),
            clipInfo.width,
            aw,
            ah,
            clipInfo.black_level ? clipInfo.black_level : 512U,
            clipInfo.white_level ? clipInfo.white_level : 65535U,
            self.asShotKelvin,
            autoColorMode,
            previewBgra.data(),
            previewW * 4,
            static_cast<uint32_t>(previewW),
            static_cast<uint32_t>(previewH),
            false /* BGRA8 */,
            false /* top-down */,
            wb_pre,
            &st,
            false,
            clipInfo.iso ? clipInfo.iso : 800U);
    }
    if (!gpu_ok) {
        sraw::debayer_to_bgra(
            cachedBayer.data(),
            clipInfo.width,
            aw,
            ah,
            clipInfo.black_level ? clipInfo.black_level : 512U,
            clipInfo.white_level ? clipInfo.white_level : 65535U,
            self.asShotKelvin,
            autoColorMode,
            previewBgra.data(),
            previewW * 4,
            static_cast<uint32_t>(previewW),
            static_cast<uint32_t>(previewH),
            false /* BGRA8 */,
            false /* top-down */,
            wb_pre,
            &st,
            false,
            clipInfo.iso ? clipInfo.iso : 800U);
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    NSImage *pimg = make_nsimage_from_bgra8(previewBgra.data(), previewW, previewH);
    if (pimg) [self.previewImageView setImage:pimg];

    const int sw = 368;
    const int sh = 248;
    scopeBgra.resize(static_cast<size_t>(sw) * sh * 4U);
    bool eff_slog3 = (st.color_space == 2U) || (st.color_space == 0U && autoColorMode == sraw::COLOR_SLOG3_SGAMUT3_CINE);
    if (st.lut_enabled && st.lut_intensity >= 0.5f) eff_slog3 = false;
    render_rgb_waveform_bgra8(previewBgra.data(), previewW, previewH, eff_slog3, scopeBgra.data(), sw, sh);

    NSImage *wimg = make_nsimage_from_bgra8(scopeBgra.data(), sw, sh);
    if (wimg) [self.waveformImageView setImage:wimg];

    if (self.perfBadgeLabel) {
        [self.perfBadgeLabel setStringValue:[NSString stringWithFormat:@"%s • %.2f ms",
                                             gpu_ok ? "Metal GPU" : "CPU GCD", ms]];
    }
}

- (void)syncLabelsAndPreview:(BOOL)reloadFrame {
    uint32_t fidx = self.scrubSlider ? static_cast<uint32_t>(std::lround([self.scrubSlider doubleValue])) : 0U;
    size_t tot_f = std::max<size_t>(1U, clipInfo.frames.size());
    if (fidx >= tot_f) fidx = static_cast<uint32_t>(tot_f - 1U);

    if (self.scrubLabel) {
        uint32_t nom_fps = std::max(1U, (clipInfo.fps_num + clipInfo.fps_den / 2U) / std::max(1U, clipInfo.fps_den));
        if (nom_fps >= 100U) nom_fps /= 2U;
        auto bcd = [](uint32_t b) -> uint32_t { return ((b >> 4) & 0xFU) * 10U + (b & 0xFU); };
        uint32_t hh = bcd((clipInfo.tc_packed >> 24) & 0x3FU);
        uint32_t mm = bcd((clipInfo.tc_packed >> 16) & 0x7FU);
        uint32_t ss = bcd((clipInfo.tc_packed >> 8)  & 0x7FU);
        uint32_t ff = bcd(clipInfo.tc_packed & 0x3FU);
        uint64_t tot = (((static_cast<uint64_t>(hh) * 60ULL + mm) * 60ULL + ss) * nom_fps) + ff + fidx;
        uint32_t o_ff = static_cast<uint32_t>(tot % nom_fps); tot /= nom_fps;
        uint32_t o_ss = static_cast<uint32_t>(tot % 60ULL);   tot /= 60ULL;
        uint32_t o_mm = static_cast<uint32_t>(tot % 60ULL);   tot /= 60ULL;
        uint32_t o_hh = static_cast<uint32_t>(tot % 24ULL);
        [self.scrubLabel setStringValue:[NSString stringWithFormat:@"%02u:%02u:%02u:%02u  (%u / %zu)",
                                         o_hh, o_mm, o_ss, o_ff, fidx + 1U, tot_f]];
    }

    double ev = [self.expSlider doubleValue];
    if (std::fabs(ev) < 0.03) {
        ev = 0.0;
        [self.expSlider setDoubleValue:0.0];
    }
    [self.expLabel setStringValue:[NSString stringWithFormat:@"%+0.2f EV", ev]];

    BOOL asShot = ([self.asShotCheck state] == NSControlStateValueOn);
    [self.kelvinSlider setEnabled:!asShot];
    [self.tintSlider setEnabled:!asShot];

    int kelv = asShot ? static_cast<int>(self.asShotKelvin)
                      : static_cast<int>(std::lround([self.kelvinSlider doubleValue] / 50.0) * 50);
    [self.kelvinLabel setStringValue:asShot ? [NSString stringWithFormat:@"%d K (As Shot)", kelv]
                                            : [NSString stringWithFormat:@"%d K", kelv]];

    int tint = asShot ? 0 : static_cast<int>(std::lround([self.tintSlider doubleValue]));
    [self.tintLabel setStringValue:[NSString stringWithFormat:@"%+d", tint]];

    int hlp = static_cast<int>(std::lround([self.hlSlider doubleValue] * 100.0));
    [self.hlLabel setStringValue:[NSString stringWithFormat:@"%d%%", hlp]];

    BOOL hasLut = !currentLutPath.empty();
    [self.lutCheck setEnabled:hasLut];
    BOOL lutOn = hasLut && ([self.lutCheck state] == NSControlStateValueOn);
    [self.lutMixSlider setEnabled:lutOn];
    int lmix = static_cast<int>(std::lround([self.lutMixSlider doubleValue] * 100.0));
    [self.lutMixLabel setStringValue:[NSString stringWithFormat:@"%d%%", lmix]];

    if (!hasLut) {
        [self.lutNameLabel setStringValue:@"No .cube 3D LUT loaded"];
    } else {
        NSString *nsPath = [NSString stringWithUTF8String:currentLutPath.c_str()];
        sraw::RawDecodeSettings probe{};
        probe.magic = sraw::kPrefsMagicSRWP;
        probe.version = 2U;
        probe.lut_enabled = 1U;
        probe.lut_intensity = 1.0f;
        std::strncpy(probe.lut_path, currentLutPath.c_str(), sizeof(probe.lut_path) - 1U);
        auto lutObj = sraw::get_cached_cube_lut(&probe);
        if (lutObj && lutObj->valid) {
            [self.lutNameLabel setStringValue:[NSString stringWithFormat:@"%@ (%ux%ux%u)",
                                               [nsPath lastPathComponent], lutObj->size, lutObj->size, lutObj->size]];
        } else {
            [self.lutNameLabel setStringValue:[NSString stringWithFormat:@"%@ (Invalid .cube)",
                                               [nsPath lastPathComponent]]];
        }
    }

    if (reloadFrame || !hasValidBayer) {
        [self ensureFrameLoaded:fidx];
    }
    [self refreshPreviewAndWaveform];
}

- (void)onControlChanged:(id)sender {
    (void)sender;
    [self syncLabelsAndPreview:NO];
}

- (void)onScrubChanged:(id)sender {
    (void)sender;
    [self syncLabelsAndPreview:YES];
}

- (void)onBrowseLut:(id)sender {
    (void)sender;
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    [panel setTitle:@"Select 3D LUT (.cube)"];
    [panel setCanChooseFiles:YES];
    [panel setCanChooseDirectories:NO];
    [panel setAllowsMultipleSelection:NO];
    [panel setAllowedFileTypes:@[@"cube", @"CUBE"]];
    if ([panel runModal] == NSModalResponseOK && [[panel URLs] count] > 0) {
        NSURL *url = [[panel URLs] firstObject];
        const char *u8 = [[url path] UTF8String];
        if (u8 && u8[0]) {
            sraw::CubeLut3D testLut;
            if (!sraw::load_cube_lut_3d(u8, testLut)) {
                NSAlert *al = [[NSAlert alloc] init];
                [al setAlertStyle:NSAlertStyleWarning];
                [al setMessageText:@"Unsupported or Invalid .cube File"];
                [al setInformativeText:@"Please select a valid 3D LUT (.cube) containing LUT_3D_SIZE (e.g. 17, 33, or 65)."];
                [al runModal];
                return;
            }
            currentLutPath = u8;
            [self.lutCheck setState:NSControlStateValueOn];
            [self syncLabelsAndPreview:NO];
        }
    }
}

- (void)onClearLut:(id)sender {
    (void)sender;
    currentLutPath.clear();
    [self.lutCheck setState:NSControlStateValueOff];
    [self syncLabelsAndPreview:NO];
}

- (void)onReset:(id)sender {
    (void)sender;
    sraw::init_default_raw_settings(initialSettings, self.asShotKelvin);
    [self.colorPopup selectItemAtIndex:0];
    [self.expSlider setDoubleValue:0.0];
    [self.asShotCheck setState:NSControlStateValueOn];
    [self.kelvinSlider setDoubleValue:static_cast<double>(self.asShotKelvin)];
    [self.tintSlider setDoubleValue:0.0];
    [self.hlSlider setDoubleValue:1.0];
    currentLutPath.clear();
    [self.lutCheck setState:NSControlStateValueOff];
    [self.lutMixSlider setDoubleValue:1.0];
    [self.metalCheck setState:sraw::metal_is_available() ? NSControlStateValueOn : NSControlStateValueOff];
    [self syncLabelsAndPreview:NO];
}

- (void)onOK:(id)sender {
    (void)sender;
    self.outcome = NSModalResponseOK;
    [NSApp stopModalWithCode:NSModalResponseOK];
    [self.window orderOut:nil];
}

- (void)onCancel:(id)sender {
    (void)sender;
    self.outcome = NSModalResponseCancel;
    [NSApp stopModalWithCode:NSModalResponseCancel];
    [self.window orderOut:nil];
}
@end

namespace sraw {

bool metal_is_available() {
    return metal_ctx().ok;
}

bool metal_debayer_to_bgra(
    const uint16_t *bayer,
    uint32_t src_stride,
    uint32_t act_w,
    uint32_t act_h,
    uint32_t black_level,
    uint32_t white_level,
    uint32_t wb_kelvin,
    ColorOutputMode default_color_mode,
    uint8_t *dst_base,
    int32_t dst_row_bytes,
    uint32_t dst_w,
    uint32_t dst_h,
    bool is_float32,
    bool bottom_up,
    bool wb_premultiplied,
    const RawDecodeSettings *settings,
    bool force_linear_709,
    uint32_t clip_iso)
{
    if (!bayer || !dst_base || dst_w == 0 || dst_h == 0 || act_w < 4 || act_h < 4) return false;
    const MetalContext &ctx = metal_ctx();
    if (!ctx.ok) return false;

    @autoreleasepool {
        static thread_local ThreadGpuBuffers tls;
        size_t src_bytes = static_cast<size_t>(src_stride) * act_h * sizeof(uint16_t);
        if (tls.src_cap < src_bytes || !tls.src_buf) {
            size_t alloc_sz = std::max<size_t>(src_bytes, 4288U * 2848U * sizeof(uint16_t));
            tls.src_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.src_buf) { tls.src_cap = 0; return false; }
            tls.src_cap = alloc_sz;
        }
        std::memcpy([tls.src_buf contents], bayer, src_bytes);

        return encode_and_run_metal_debayer(
            ctx, nil, tls.src_buf, src_stride, act_w, act_h,
            black_level, white_level, wb_kelvin, default_color_mode,
            dst_base, dst_row_bytes, dst_w, dst_h,
            is_float32, bottom_up, wb_premultiplied, settings, force_linear_709, clip_iso, tls);
    }
}

bool metal_decode_and_debayer_to_bgra(
    int fd,
    uint64_t payload_file_off,
    uint32_t payload_len,
    const uint8_t *opt_payload_ptr,
    uint32_t raw_fmt,
    uint64_t bayer_cache_key,
    uint32_t width,
    uint32_t height,
    uint32_t act_w,
    uint32_t act_h,
    uint32_t black_level,
    uint32_t white_level,
    uint32_t wb_kelvin,
    ColorOutputMode default_color_mode,
    uint8_t *dst_base,
    int32_t dst_row_bytes,
    uint32_t dst_w,
    uint32_t dst_h,
    bool is_float32,
    bool bottom_up,
    bool wb_premultiplied,
    const RawDecodeSettings *settings,
    bool force_linear_709,
    uint32_t clip_iso)
{
    if (!dst_base || dst_w == 0 || dst_h == 0 || width < 4 || height < 4 || act_w < 4 || act_h < 4) return false;
    if (raw_fmt == 7U && (width / 64U) > 128U) return false;
    const MetalContext &ctx = metal_ctx();
    if (!ctx.ok) return false;

    @autoreleasepool {
        static thread_local ThreadGpuBuffers tls;
        size_t bayer_bytes = static_cast<size_t>(width) * height * sizeof(uint16_t);

        // 1. Check 12-slot process-wide GPU unpacked-Bayer LRU cache (0 disk I/O + 0 unpack on hit!)
        if (bayer_cache_key != 0ULL) {
            id<MTLBuffer> cached_buf = nil;
            {
                std::lock_guard<std::mutex> lk(ctx.bayer_cache_mu);
                for (int i = 0; i < MetalContext::kNumBayerSlots; ++i) {
                    if (ctx.bayer_slots[i].buf != nil &&
                        ctx.bayer_slots[i].key == bayer_cache_key &&
                        ctx.bayer_slots[i].width == width &&
                        ctx.bayer_slots[i].height == height &&
                        ctx.bayer_slots[i].cap >= bayer_bytes) {
                        ctx.bayer_slots[i].last_use = ++ctx.bayer_use_clock;
                        cached_buf = ctx.bayer_slots[i].buf;
                        break;
                    }
                }
            }
            if (cached_buf != nil) {
                return encode_and_run_metal_debayer(
                    ctx, nil, cached_buf, width, act_w, act_h,
                    black_level, white_level, wb_kelvin, default_color_mode,
                    dst_base, dst_row_bytes, dst_w, dst_h,
                    is_float32, bottom_up, wb_premultiplied, settings, force_linear_709, clip_iso, tls);
            }
        }

        // 2. Cache miss: read compressed payload directly into shared MTLBuffer (single copy from page cache / disk)
        if (payload_len == 0U) return false;
        if (!tls.comp_buf || tls.comp_cap < payload_len) {
            size_t alloc_sz = std::max<size_t>(payload_len, 12212224U);
            tls.comp_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.comp_buf) { tls.comp_cap = 0; return false; }
            tls.comp_cap = alloc_sz;
        }
        if (opt_payload_ptr) {
            std::memcpy([tls.comp_buf contents], opt_payload_ptr, payload_len);
        } else {
            if (fd < 0 || !sraw::pread_exact(fd, [tls.comp_buf contents], payload_len, payload_file_off)) {
                return false;
            }
        }

        // 3. Allocate a private GPU Bayer buffer, encode BOTH GPU unpack AND GPU debayer into 1 command buffer!
        id<MTLBuffer> unpacked_buf = [ctx.device newBufferWithLength:bayer_bytes options:MTLResourceStorageModePrivate];
        if (!unpacked_buf) return false;

        id<MTLCommandBuffer> cmd = [ctx.queue commandBuffer];
        if (!cmd) return false;
        if (!encode_metal_unpack_commands(ctx, cmd, tls.comp_buf, payload_len, width, height, raw_fmt, unpacked_buf, tls)) {
            return false;
        }

        bool ok = encode_and_run_metal_debayer(
            ctx, cmd, unpacked_buf, width, act_w, act_h,
            black_level, white_level, wb_kelvin, default_color_mode,
            dst_base, dst_row_bytes, dst_w, dst_h,
            is_float32, bottom_up, wb_premultiplied, settings, force_linear_709, clip_iso, tls);
        if (!ok) return false;

        // 4. Publish completed GPU Bayer buffer into 12-slot LRU cache (safe against concurrent readers!)
        if (bayer_cache_key != 0ULL) {
            std::lock_guard<std::mutex> lk(ctx.bayer_cache_mu);
            int victim = 0;
            uint64_t oldest = UINT64_MAX;
            for (int i = 0; i < MetalContext::kNumBayerSlots; ++i) {
                if (ctx.bayer_slots[i].key == bayer_cache_key) {
                    victim = i;
                    break;
                }
                if (ctx.bayer_slots[i].buf == nil) {
                    victim = i;
                    break;
                }
                if (ctx.bayer_slots[i].last_use < oldest) {
                    oldest = ctx.bayer_slots[i].last_use;
                    victim = i;
                }
            }
            ctx.bayer_slots[victim].buf      = unpacked_buf;
            ctx.bayer_slots[victim].cap      = bayer_bytes;
            ctx.bayer_slots[victim].key      = bayer_cache_key;
            ctx.bayer_slots[victim].last_use = ++ctx.bayer_use_clock;
            ctx.bayer_slots[victim].width    = width;
            ctx.bayer_slots[victim].height   = height;
        }
        return true;
    }
}

bool metal_prefetch_bayer_to_cache(
    int fd,
    uint64_t payload_file_off,
    uint32_t payload_len,
    uint32_t raw_fmt,
    uint64_t bayer_cache_key,
    uint32_t width,
    uint32_t height)
{
    if (fd < 0 || payload_len == 0U || bayer_cache_key == 0ULL || width < 4U || height < 4U) return false;
    if (raw_fmt == 7U && (width / 64U) > 128U) return false;
    const MetalContext &ctx = metal_ctx();
    if (!ctx.ok) return false;

    size_t bayer_bytes = static_cast<size_t>(width) * height * sizeof(uint16_t);
    int inflight_slot = -1;
    {
        std::lock_guard<std::mutex> lk(ctx.bayer_cache_mu);
        for (int i = 0; i < MetalContext::kNumBayerSlots; ++i) {
            if (ctx.bayer_slots[i].buf != nil &&
                ctx.bayer_slots[i].key == bayer_cache_key &&
                ctx.bayer_slots[i].width == width &&
                ctx.bayer_slots[i].height == height &&
                ctx.bayer_slots[i].cap >= bayer_bytes) {
                return true;
            }
        }
        for (int i = 0; i < 8; ++i) {
            if (ctx.inflight_keys[i] == bayer_cache_key) return true;
            if (inflight_slot < 0 && ctx.inflight_keys[i] == 0ULL) inflight_slot = i;
        }
        if (inflight_slot >= 0) ctx.inflight_keys[inflight_slot] = bayer_cache_key;
    }
    auto clear_inflight = [&]() {
        if (inflight_slot >= 0) {
            std::lock_guard<std::mutex> lk(ctx.bayer_cache_mu);
            if (ctx.inflight_keys[inflight_slot] == bayer_cache_key) {
                ctx.inflight_keys[inflight_slot] = 0ULL;
            }
        }
    };

    @autoreleasepool {
        static thread_local ThreadGpuBuffers tls;
        if (!tls.comp_buf || tls.comp_cap < payload_len) {
            size_t alloc_sz = std::max<size_t>(payload_len, 12212224U);
            tls.comp_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.comp_buf) { tls.comp_cap = 0; clear_inflight(); return false; }
            tls.comp_cap = alloc_sz;
        }
        if (!sraw::pread_exact(fd, [tls.comp_buf contents], payload_len, payload_file_off)) {
            clear_inflight();
            return false;
        }

        id<MTLBuffer> unpacked_buf = [ctx.device newBufferWithLength:bayer_bytes options:MTLResourceStorageModePrivate];
        if (!unpacked_buf) { clear_inflight(); return false; }

        id<MTLCommandBuffer> cmd = [ctx.queue commandBuffer];
        if (!cmd || !encode_metal_unpack_commands(ctx, cmd, tls.comp_buf, payload_len, width, height, raw_fmt, unpacked_buf, tls)) {
            clear_inflight();
            return false;
        }
        [cmd commit];
        [cmd waitUntilCompleted];
        if ([cmd status] != MTLCommandBufferStatusCompleted) {
            clear_inflight();
            return false;
        }

        {
            std::lock_guard<std::mutex> lk(ctx.bayer_cache_mu);
            if (inflight_slot >= 0 && ctx.inflight_keys[inflight_slot] == bayer_cache_key) {
                ctx.inflight_keys[inflight_slot] = 0ULL;
                inflight_slot = -1;
            }
            int victim = 0;
            uint64_t oldest = UINT64_MAX;
            for (int i = 0; i < MetalContext::kNumBayerSlots; ++i) {
                if (ctx.bayer_slots[i].key == bayer_cache_key) { victim = i; break; }
                if (ctx.bayer_slots[i].buf == nil) { victim = i; break; }
                if (ctx.bayer_slots[i].last_use < oldest) {
                    oldest = ctx.bayer_slots[i].last_use;
                    victim = i;
                }
            }
            ctx.bayer_slots[victim].buf      = unpacked_buf;
            ctx.bayer_slots[victim].cap      = bayer_bytes;
            ctx.bayer_slots[victim].key      = bayer_cache_key;
            ctx.bayer_slots[victim].last_use = ++ctx.bayer_use_clock;
            ctx.bayer_slots[victim].width    = width;
            ctx.bayer_slots[victim].height   = height;
        }
        return true;
    }
}

bool metal_unpack_bayer_u16(
    const uint8_t *payload,
    size_t payload_len,
    uint32_t width,
    uint32_t height,
    uint32_t raw_fmt,
    uint16_t *out_bayer)
{
    if (!payload || !out_bayer || payload_len == 0U || width < 4 || height < 4) return false;
    const MetalContext &ctx = metal_ctx();
    if (!ctx.ok) return false;

    @autoreleasepool {
        static thread_local ThreadGpuBuffers tls;
        if (!tls.comp_buf || tls.comp_cap < payload_len) {
            size_t alloc_sz = std::max<size_t>(payload_len, 12212224U);
            tls.comp_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.comp_buf) { tls.comp_cap = 0; return false; }
            tls.comp_cap = alloc_sz;
        }
        size_t bayer_bytes = static_cast<size_t>(width) * height * sizeof(uint16_t);
        if (!tls.src_buf || tls.src_cap < bayer_bytes) {
            size_t alloc_sz = std::max<size_t>(bayer_bytes, 4288U * 2848U * sizeof(uint16_t));
            tls.src_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.src_buf) { tls.src_cap = 0; return false; }
            tls.src_cap = alloc_sz;
        }
        std::memcpy([tls.comp_buf contents], payload, payload_len);

        id<MTLCommandBuffer> cmd = [ctx.queue commandBuffer];
        if (!cmd) return false;
        if (!encode_metal_unpack_commands(ctx, cmd, tls.comp_buf, static_cast<uint32_t>(payload_len), width, height, raw_fmt, tls.src_buf, tls)) {
            return false;
        }
        [cmd commit];
        [cmd waitUntilCompleted];
        if ([cmd status] != MTLCommandBufferStatusCompleted) return false;

        std::memcpy(out_bayer, [tls.src_buf contents], bayer_bytes);
        return true;
    }
}

bool show_source_settings_dialog(
    const char *clip_display_name,
    const char *clip_file_path,
    const ClipInfo &clip,
    ColorOutputMode auto_detected_mode,
    RawDecodeSettings *io_settings)
{
    if (!io_settings) return false;
    if (io_settings->magic != kPrefsMagicSRWP) {
        init_default_raw_settings(*io_settings, clip.wb_kelvin);
    }

    __block bool accepted = false;
    auto present_block = ^{
        @autoreleasepool {
            NSPanel *win = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 864, 656)
                                                      styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                                                        backing:NSBackingStoreBuffered
                                                          defer:NO];
            [win setTitle:@"Sony 12-bit SRAW Source Settings"];
            [win setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];
            [win setReleasedWhenClosed:NO];
            [win center];

            NSView *cv = [win contentView];
            SrawSettingsDialogTarget *target = [[SrawSettingsDialogTarget alloc] init];
            target.window = win;
            target.asShotKelvin = (clip.wb_kelvin >= 2000U && clip.wb_kelvin <= 12000U) ? clip.wb_kelvin : 5500U;
            target.outcome = NSModalResponseCancel;
            target->clipFilePath    = (clip_file_path && clip_file_path[0]) ? clip_file_path : "";
            target->clipInfo        = clip;
            target->autoColorMode   = auto_detected_mode;
            target->initialSettings = *io_settings;
            if (io_settings->version >= 2U && io_settings->lut_path[0] != '\0') {
                target->currentLutPath.assign(io_settings->lut_path,
                                              ::strnlen(io_settings->lut_path, sizeof(io_settings->lut_path)));
            }

            auto makeLabel = [&](NSRect frame, NSString *txt, CGFloat sz, BOOL bold, NSColor *col) {
                NSTextField *lbl = [NSTextField labelWithString:txt];
                [lbl setFrame:frame];
                [lbl setFont:bold ? [NSFont boldSystemFontOfSize:sz] : [NSFont systemFontOfSize:sz]];
                if (col) [lbl setTextColor:col];
                [lbl setLineBreakMode:NSLineBreakByTruncatingMiddle];
                [cv addSubview:lbl];
                return lbl;
            };

            const char *fmt_name = (clip.raw_fmt == 4U) ? "12-bit RDC4 SRAW-LT"
                                 : (clip.raw_fmt == 5U) ? "12-bit RDC5 SRAW-LT v2"
                                 : (clip.raw_fmt == 6U) ? "12-bit RDC6 SRAW-HQ"
                                 : (clip.raw_fmt == 7U) ? "12-bit RDC7 SRAW-LT"
                                                        : "16-bit RAW16";
            NSString *cname = [NSString stringWithUTF8String:(clip_display_name && clip_display_name[0]) ? clip_display_name : "Sony SRAW Clip"];
            NSString *shutterStr = (clip.shutter_angle_mdeg >= 1000U)
                ? [NSString stringWithFormat:@"%.1f°", clip.shutter_angle_mdeg / 1000.0]
                : [NSString stringWithFormat:@"%u/%us", clip.shutter_num ? clip.shutter_num : 1U, clip.shutter_den ? clip.shutter_den : 50U];
            std::string gammaLbl = clip.friendly_gamma_label();
            NSMutableString *lensMeta = [NSMutableString string];
            if (clip.lens_model[0] != '\0') {
                [lensMeta appendFormat:@"  •  %s", clip.lens_model];
            }
            if (clip.f_number_x100 > 0U) {
                [lensMeta appendFormat:@" f/%.1f", clip.f_number_x100 / 100.0];
            }
            if (clip.focal_length_x100 > 0U && clip.lens_model[0] == '\0') {
                [lensMeta appendFormat:@"  •  %.1fmm", clip.focal_length_x100 / 100.0];
            }
            uint32_t effBaseIso = clip.effective_base_iso();
            uint32_t shotIso    = clip.iso ? clip.iso : effBaseIso;
            NSString *isoStr = (clip.exposure_index >= 40U && clip.exposure_index != shotIso)
                ? [NSString stringWithFormat:@"Base ISO %u (%u EI)", effBaseIso, clip.exposure_index]
                : (shotIso != effBaseIso
                       ? [NSString stringWithFormat:@"ISO %u (Base %u)", shotIso, effBaseIso]
                       : [NSString stringWithFormat:@"Base ISO %u", effBaseIso]);
            NSString *sub = [NSString stringWithFormat:@"%@  •  %ux%u (%s)  •  %.3f fps  •  %@  •  %@  •  %u K (%s)  •  %s%@",
                             cname, clip.active_w, clip.active_h, fmt_name,
                             static_cast<double>(clip.fps_num) / std::max(1U, clip.fps_den),
                             isoStr,
                             shutterStr,
                             target.asShotKelvin,
                             clip.wb_mode_label(),
                             gammaLbl.c_str(),
                             lensMeta];

            makeLabel(NSMakeRect(24, 616, 620, 24), @"Sony BIONZ XR 12-bit RAW Decode, 3D LUT & Live Scopes", 15.0, YES, [NSColor whiteColor]);
            target.perfBadgeLabel = makeLabel(NSMakeRect(660, 618, 180, 18), @"Metal GPU", 11.5, YES, [NSColor systemGreenColor]);
            [target.perfBadgeLabel setAlignment:NSTextAlignmentRight];
            makeLabel(NSMakeRect(24, 594, 816, 18), sub, 11.5, NO, [NSColor secondaryLabelColor]);

            // ---------- Live Metal Preview (Left) + RGB Phosphor Waveform Scope (Right) ----------
            NSBox *prevBox = [[NSBox alloc] initWithFrame:NSMakeRect(24, 340, 436, 248)];
            [prevBox setBoxType:NSBoxCustom];
            [prevBox setFillColor:[NSColor colorWithCalibratedWhite:0.05 alpha:1.0]];
            [prevBox setBorderColor:[NSColor colorWithCalibratedWhite:0.22 alpha:1.0]];
            [prevBox setBorderWidth:1.0];
            [prevBox setCornerRadius:6.0];
            [prevBox setContentViewMargins:NSMakeSize(0, 0)];
            [cv addSubview:prevBox];

            NSImageView *pView = [[NSImageView alloc] initWithFrame:NSMakeRect(4, 4, 428, 240)];
            [pView setImageScaling:NSImageScaleProportionallyUpOrDown];
            [[prevBox contentView] addSubview:pView];
            target.previewImageView = pView;

            NSBox *wfmBox = [[NSBox alloc] initWithFrame:NSMakeRect(472, 340, 368, 248)];
            [wfmBox setBoxType:NSBoxCustom];
            [wfmBox setFillColor:[NSColor colorWithCalibratedRed:0.043 green:0.051 blue:0.071 alpha:1.0]];
            [wfmBox setBorderColor:[NSColor colorWithCalibratedWhite:0.22 alpha:1.0]];
            [wfmBox setBorderWidth:1.0];
            [wfmBox setCornerRadius:6.0];
            [wfmBox setContentViewMargins:NSMakeSize(0, 0)];
            [cv addSubview:wfmBox];

            NSImageView *wView = [[NSImageView alloc] initWithFrame:NSMakeRect(0, 0, 368, 248)];
            [wView setImageScaling:NSImageScaleAxesIndependently];
            [[wfmBox contentView] addSubview:wView];
            target.waveformImageView = wView;

            // ---------- Interactive Clip Frame Scrubber ----------
            size_t frameCount = std::max<size_t>(1U, clip.frames.size());
            uint32_t initFrame = std::min<uint32_t>(io_settings->preview_frame, static_cast<uint32_t>(frameCount - 1U));
            makeLabel(NSMakeRect(24, 304, 120, 20), @"Preview Frame:", 12.0, NO, nil);
            NSSlider *scSl = [NSSlider sliderWithValue:static_cast<double>(initFrame)
                                              minValue:0.0
                                              maxValue:static_cast<double>(frameCount - 1U)
                                                target:target
                                                action:@selector(onScrubChanged:)];
            [scSl setFrame:NSMakeRect(150, 304, 514, 22)];
            [scSl setContinuous:YES];
            [scSl setEnabled:(frameCount > 1U)];
            [cv addSubview:scSl];
            target.scrubSlider = scSl;

            NSTextField *scLbl = makeLabel(NSMakeRect(672, 304, 168, 20), @"00:00:00:00", 11.5, YES, nil);
            [scLbl setFont:[NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightMedium]];
            [scLbl setAlignment:NSTextAlignmentRight];
            target.scrubLabel = scLbl;

            // 1. Color Space / Gamma + Metal GPU Checkbox
            makeLabel(NSMakeRect(24, 264, 140, 20), @"Color Space / Gamma:", 12.5, NO, nil);
            NSPopUpButton *cpop = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(170, 260, 336, 26) pullsDown:NO];
            NSString *autoDesc = (auto_detected_mode == COLOR_SLOG3_SGAMUT3_CINE)
                                     ? @"Auto (S-Log3 / S-Gamut3.Cine)"
                                     : @"Auto (Sony S-Cinetone Filmic)";
            [cpop addItemsWithTitles:@[
                autoDesc,
                @"Sony S-Cinetone (Filmic Rec.709)",
                @"Sony S-Log3 / S-Gamut3.Cine (for LUT / Cine EI)",
                @"Linear Rec.709 (32-bit Float Scene-Referred)",
                @"Rec.709 Standard (Soft Knee)"
            ]];
            [cpop setTarget:target];
            [cpop setAction:@selector(onControlChanged:)];
            [cpop selectItemAtIndex:std::min<uint32_t>(io_settings->color_space, 4U)];
            [cv addSubview:cpop];
            target.colorPopup = cpop;

            NSString *gpuTitle = metal_is_available()
                                     ? @"Apple Metal GPU Debayer & 3D LUT"
                                     : @"Apple Metal GPU (Unavailable - CPU GCD)";
            NSButton *mChk = [NSButton checkboxWithTitle:gpuTitle target:target action:@selector(onControlChanged:)];
            [mChk setFrame:NSMakeRect(530, 263, 300, 20)];
            [mChk setEnabled:metal_is_available()];
            [mChk setState:(io_settings->use_metal_gpu != 0U && metal_is_available()) ? NSControlStateValueOn : NSControlStateValueOff];
            [cv addSubview:mChk];
            target.metalCheck = mChk;

            // 2. Exposure (EV) & Highlight Recovery side-by-side
            makeLabel(NSMakeRect(24, 224, 140, 20), @"Exposure Offset:", 12.5, NO, nil);
            NSSlider *esl = [NSSlider sliderWithValue:io_settings->exposure_ev
                                             minValue:-6.0
                                             maxValue:6.0
                                               target:target
                                               action:@selector(onControlChanged:)];
            [esl setFrame:NSMakeRect(170, 224, 206, 22)];
            [esl setContinuous:YES];
            [cv addSubview:esl];
            target.expSlider = esl;
            target.expLabel = makeLabel(NSMakeRect(384, 224, 82, 20), @"+0.00 EV", 12.0, YES, nil);

            makeLabel(NSMakeRect(478, 224, 130, 20), @"Highlight Recovery:", 12.5, NO, nil);
            NSSlider *hsl = [NSSlider sliderWithValue:io_settings->highlight_recovery
                                             minValue:0.0
                                             maxValue:1.0
                                               target:target
                                               action:@selector(onControlChanged:)];
            [hsl setFrame:NSMakeRect(612, 224, 168, 22)];
            [hsl setContinuous:YES];
            [cv addSubview:hsl];
            target.hlSlider = hsl;
            target.hlLabel = makeLabel(NSMakeRect(786, 224, 54, 20), @"100%", 12.0, NO, nil);

            // 3. White Balance Row (As-Shot Checkbox + Kelvin + Tint)
            NSButton *asChk = [NSButton checkboxWithTitle:@"Use Camera As-Shot White Balance"
                                                   target:target
                                                   action:@selector(onControlChanged:)];
            [asChk setFrame:NSMakeRect(170, 190, 280, 20)];
            [asChk setState:(io_settings->use_as_shot_wb != 0U) ? NSControlStateValueOn : NSControlStateValueOff];
            [cv addSubview:asChk];
            target.asShotCheck = asChk;

            makeLabel(NSMakeRect(24, 156, 140, 20), @"Color Temp (Kelvin):", 12.5, NO, nil);
            NSSlider *ksl = [NSSlider sliderWithValue:io_settings->wb_kelvin
                                             minValue:2000.0
                                             maxValue:12000.0
                                               target:target
                                               action:@selector(onControlChanged:)];
            [ksl setFrame:NSMakeRect(170, 156, 194, 22)];
            [ksl setContinuous:YES];
            [cv addSubview:ksl];
            target.kelvinSlider = ksl;
            target.kelvinLabel = makeLabel(NSMakeRect(370, 156, 108, 20), @"5500 K", 11.5, NO, nil);

            makeLabel(NSMakeRect(478, 156, 130, 20), @"Tint (Green / Mag):", 12.5, NO, nil);
            NSSlider *tsl = [NSSlider sliderWithValue:io_settings->wb_tint
                                             minValue:-100.0
                                             maxValue:100.0
                                               target:target
                                               action:@selector(onControlChanged:)];
            [tsl setFrame:NSMakeRect(612, 156, 168, 22)];
            [tsl setContinuous:YES];
            [cv addSubview:tsl];
            target.tintSlider = tsl;
            target.tintLabel = makeLabel(NSMakeRect(786, 156, 54, 20), @"+0", 12.0, NO, nil);

            // 4. Creative / Technical 3D LUT (.cube) Loader + Mix Slider
            makeLabel(NSMakeRect(24, 112, 140, 20), @"3D LUT (.cube):", 12.5, NO, nil);
            NSButton *lChk = [NSButton checkboxWithTitle:@"Apply 3D LUT:"
                                                  target:target
                                                  action:@selector(onControlChanged:)];
            [lChk setFrame:NSMakeRect(170, 112, 116, 20)];
            [lChk setState:(io_settings->version >= 2U && io_settings->lut_enabled != 0U && io_settings->lut_path[0] != '\0')
                               ? NSControlStateValueOn
                               : NSControlStateValueOff];
            [cv addSubview:lChk];
            target.lutCheck = lChk;

            target.lutNameLabel = makeLabel(NSMakeRect(290, 112, 344, 20), @"No .cube 3D LUT loaded", 11.5, NO, [NSColor secondaryLabelColor]);

            NSButton *btnBrowse = [NSButton buttonWithTitle:@"Load .cube…" target:target action:@selector(onBrowseLut:)];
            [btnBrowse setFrame:NSMakeRect(640, 108, 120, 28)];
            [cv addSubview:btnBrowse];

            NSButton *btnClear = [NSButton buttonWithTitle:@"Clear" target:target action:@selector(onClearLut:)];
            [btnClear setFrame:NSMakeRect(764, 108, 76, 28)];
            [cv addSubview:btnClear];

            makeLabel(NSMakeRect(170, 74, 110, 20), @"LUT Intensity:", 12.0, NO, nil);
            float initMix = (io_settings->version >= 2U) ? std::clamp(io_settings->lut_intensity, 0.0f, 1.0f) : 1.0f;
            NSSlider *lmsl = [NSSlider sliderWithValue:initMix
                                              minValue:0.0
                                              maxValue:1.0
                                                target:target
                                                action:@selector(onControlChanged:)];
            [lmsl setFrame:NSMakeRect(284, 74, 220, 22)];
            [lmsl setContinuous:YES];
            [cv addSubview:lmsl];
            target.lutMixSlider = lmsl;
            target.lutMixLabel = makeLabel(NSMakeRect(512, 74, 60, 20), @"100%", 12.0, NO, nil);

            // 5. Action Buttons (Reset As Shot | Cancel | OK)
            NSButton *btnReset = [NSButton buttonWithTitle:@"Reset As Shot" target:target action:@selector(onReset:)];
            [btnReset setFrame:NSMakeRect(20, 18, 134, 30)];
            [cv addSubview:btnReset];

            NSButton *btnCancel = [NSButton buttonWithTitle:@"Cancel" target:target action:@selector(onCancel:)];
            [btnCancel setFrame:NSMakeRect(642, 18, 96, 30)];
            [btnCancel setKeyEquivalent:@"\x1b"];
            [cv addSubview:btnCancel];

            NSButton *btnOK = [NSButton buttonWithTitle:@"OK" target:target action:@selector(onOK:)];
            [btnOK setFrame:NSMakeRect(746, 18, 98, 30)];
            [btnOK setKeyEquivalent:@"\r"];
            [cv addSubview:btnOK];

            [target syncLabelsAndPreview:YES];
            [NSApp activateIgnoringOtherApps:YES];
            [win makeKeyAndOrderFront:nil];
            [NSApp runModalForWindow:win];

            if (target.outcome == NSModalResponseOK) {
                uint32_t next_rev = io_settings->revision + 1U;
                [target collectCurrentSettings:io_settings];
                io_settings->magic    = kPrefsMagicSRWP;
                io_settings->version  = 2U;
                io_settings->revision = next_rev;
                accepted = true;
            }
            [win close];
        }
    };

    if ([NSThread isMainThread]) {
        present_block();
    } else {
        dispatch_sync(dispatch_get_main_queue(), present_block);
    }
    return accepted;
}

} // namespace sraw
