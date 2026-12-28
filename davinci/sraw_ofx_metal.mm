/*
 * sraw_ofx_metal.mm — Apple Metal GPU Compute + Multi-Core CPU Debayer & Color Science Engine
 * for DaVinci Resolve OpenFX 1.4 (SRAWStudio.ofx.bundle).
 *
 * Writes RGBA32Float directly into DaVinci Resolve's VRAM id<MTLBuffer> on Resolve's live
 * id<MTLCommandQueue> (_pMetalCmdQ) with zero GPU->CPU readback, hardware MTLTextureType3D
 * (RGBA16Float) trilinear .cube 3D LUT sampling, and exact Blackmagic DaVinci Wide Gamut /
 * DaVinci Intermediate, Sony S-Log3 / S-Gamut3.Cine, ACEScct / AP1, and Rec.709 transforms.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "sraw_ofx_metal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace sraw_ofx {

namespace {

static inline void mul3x3(const float a[9], const float b[9], float out[9]) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out[r * 3 + c] = a[r * 3 + 0] * b[0 * 3 + c]
                           + a[r * 3 + 1] * b[1 * 3 + c]
                           + a[r * 3 + 2] * b[2 * 3 + c];
        }
    }
}

// Calibrated Sony IMX510 Sensor Linear -> Sony S-Gamut3.Cine (D65)
static constexpr float kMtxSensorToSGamut3Cine[9] = {
     1.2450000f, -0.1950000f, -0.0500000f,
    -0.1050000f,  1.2850000f, -0.1800000f,
     0.0150000f, -0.2650000f,  1.2500000f
};

static constexpr float kMtxSensorPostWbToSGamut3Cine[9] = {
     1.2200000f, -0.1700000f, -0.0500000f,
    -0.0900000f,  1.2500000f, -0.1600000f,
     0.0100000f, -0.2400000f,  1.2300000f
};

// Calibrated Sony IMX510 Sensor Linear -> Rec.709 (D65)
static constexpr float kMtxSensorToRec709[9] = {
     1.7180000f, -0.5620000f, -0.1550000f,
    -0.1860000f,  1.6100000f, -0.4240000f,
     0.0010000f, -0.4600000f,  1.4590000f
};

static constexpr float kMtxSensorPostWbToRec709[9] = {
     1.6200000f, -0.4800000f, -0.1400000f,
    -0.1750000f,  1.4350000f, -0.2600000f,
    -0.0150000f, -0.4150000f,  1.4300000f
};

// Exact CIE 1931 D65 chromaticity transform:
// Sony S-Gamut3.Cine [R(0.766,0.275), G(0.225,0.800), B(0.089,-0.087), D65(0.3127,0.3290)]
// -> Blackmagic DaVinci Wide Gamut [R(0.8000,0.3130), G(0.1682,0.9877), B(0.0790,-0.1155), D65(0.3127,0.3290)]
// Rows sum to 1.0000000 to preserve D65 neutral achromatic axis.
static constexpr float kMtxSGamut3CineToDaVinciWG[9] = {
     0.8584877f,  0.0987467f,  0.0427656f,
     0.0247935f,  0.8698501f,  0.1053564f,
    -0.0205720f,  0.0369221f,  0.9836499f
};

// Exact CIE 1931 + Bradford D65->D60 chromatic adaptation:
// Sony S-Gamut3.Cine (D65) -> AMPAS ACES AP1 (D60)
// Rows sum to 1.0000000 to preserve neutral gray balance.
static constexpr float kMtxSGamut3CineToACESAP1[9] = {
     0.9163843f,  0.0561992f,  0.0274165f,
    -0.0103152f,  1.0537518f, -0.0434366f,
    -0.0209695f, -0.0398216f,  1.0607911f
};

// Blackmagic Design DaVinci Intermediate OETF (Official Whitepaper constants)
static inline float linear_to_davinci_intermediate(float L) {
    constexpr float DI_A       = 0.0075f;
    constexpr float DI_B       = 7.0f;
    constexpr float DI_C       = 0.07329248f;
    constexpr float DI_M       = 10.44426855f;
    constexpr float DI_LIN_CUT = 0.00262409f;
    if (L <= DI_LIN_CUT) {
        return L * DI_M;
    }
    return (std::log2(L + DI_A) + DI_B) * DI_C;
}

// AMPAS S-2016-001 ACEScct OETF
static inline float linear_to_acescct(float L) {
    if (L <= 0.0078125f) {
        return 10.5402377416545f * L + 0.0729055341958355f;
    }
    return (std::log2(L) + 9.72f) / 17.52f;
}

static inline float apply_transfer_cpu(float x, ResolveColorScience cs, bool wb_pre = false) {
    switch (cs) {
        case CS_DAVINCI_WG_INTERMEDIATE:
            return linear_to_davinci_intermediate(std::max(-0.007f, x));
        case CS_SLOG3_SGAMUT3_CINE:
            return sraw::linear_to_slog3(std::max(0.0f, x));
        case CS_ACESCCT_AP1:
            return linear_to_acescct(std::max(0.0f, x));
        case CS_REC709_SOFT:
            return wb_pre ? sraw::linear_to_scinetone(x) : sraw::linear_to_rec709_soft(x);
        case CS_LINEAR_SGAMUT3_CINE:
        default:
            return std::max(0.0f, x);
    }
}

// Portable IEEE-754 float32 -> binary16 converter for MTLPixelFormatRGBA16Float 3D LUT texture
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
        if (exp == 143 && mant != 0U) return static_cast<uint16_t>(sign | 0x7E00U);
        return static_cast<uint16_t>(sign | 0x7C00U);
    }
    uint32_t rounded = mant + 0x00001000U;
    if (rounded & 0x00800000U) {
        rounded = 0U;
        if (++exp >= 31) return static_cast<uint16_t>(sign | 0x7C00U);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (rounded >> 13));
}

static std::shared_ptr<const sraw::CubeLut3D> load_lut_cached(const char *lut_path, float lut_intensity) {
    if (!lut_path || lut_path[0] == '\0' || lut_intensity <= 0.0f) return nullptr;
    sraw::RawDecodeSettings tmp{};
    tmp.lut_enabled   = 1U;
    tmp.lut_intensity = lut_intensity;
    std::snprintf(tmp.lut_path, sizeof(tmp.lut_path), "%s", lut_path);
    return sraw::get_cached_cube_lut(&tmp);
}

struct FramingTransform {
    float scale    = 1.0f; // Source active pixels per destination pixel
    float offset_x = 0.0f; // Source X corresponding to dst X = 0
    float offset_y = 0.0f; // Source Y (top-down sensor coords) corresponding to top of dst frame
    bool  is_1to1  = false;
};

static FramingTransform compute_framing(uint32_t act_w, uint32_t act_h, uint32_t dst_w, uint32_t dst_h, FramingMode mode) {
    FramingTransform ft{};
    if (act_w == 0 || act_h == 0 || dst_w == 0 || dst_h == 0) return ft;
    if (mode == FRAMING_1TO1 || (act_w == dst_w && act_h == dst_h)) {
        ft.scale    = 1.0f;
        ft.offset_x = 0.5f * (static_cast<float>(act_w) - static_cast<float>(dst_w));
        ft.offset_y = 0.5f * (static_cast<float>(act_h) - static_cast<float>(dst_h));
        ft.is_1to1  = true;
        return ft;
    }
    float sx = static_cast<float>(act_w) / static_cast<float>(dst_w);
    float sy = static_cast<float>(act_h) / static_cast<float>(dst_h);
    // FIT: larger src-per-dst step so entire active frame fits inside dst (with letterbox/pillarbox)
    // FILL: smaller src-per-dst step so active frame fills dst completely (center crop)
    ft.scale    = (mode == FRAMING_FILL) ? std::min(sx, sy) : std::max(sx, sy);
    ft.offset_x = 0.5f * (static_cast<float>(act_w) - static_cast<float>(dst_w) * ft.scale);
    ft.offset_y = 0.5f * (static_cast<float>(act_h) - static_cast<float>(dst_h) * ft.scale);
    ft.is_1to1  = (std::fabs(ft.scale - 1.0f) < 1e-5f);
    return ft;
}

struct GpuOfxParams {
    uint32_t src_stride;
    uint32_t act_w;
    uint32_t act_h;
    uint32_t dst_w;
    uint32_t dst_h;
    uint32_t color_science;
    uint32_t flags; // bit0 = y_up (OpenFX canonical), bit1 = is_1to1, bit2 = lut_active
    uint32_t pad0;
    float    black_level;
    float    inv_range;
    float    rg;
    float    gg;
    float    bg;
    float    exp_gain;
    float    hl_rec;
    float    lut_mix;
    float    scale;
    float    offset_x;
    float    offset_y;
    float    lut_scale;
    float    m00, m01, m02, lut_bias;
    float    m10, m11, m12, pad1;
    float    m20, m21, m22, pad2;
    float    lut_dmin0, lut_dmin1, lut_dmin2, pad3;
    float    lut_dinv0, lut_dinv1, lut_dinv2, pad4;
};

static const char *kResolveOfxMetalSrc = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct GpuOfxParams {
    uint  src_stride;
    uint  act_w;
    uint  act_h;
    uint  dst_w;
    uint  dst_h;
    uint  color_science;
    uint  flags;
    uint  pad0;
    float black_level;
    float inv_range;
    float rg;
    float gg;
    float bg;
    float exp_gain;
    float hl_rec;
    float lut_mix;
    float scale;
    float offset_x;
    float offset_y;
    float lut_scale;
    float m00, m01, m02, lut_bias;
    float m10, m11, m12, pad1;
    float m20, m21, m22, pad2;
    float lut_dmin0, lut_dmin1, lut_dmin2, pad3;
    float lut_dinv0, lut_dinv1, lut_dinv2, pad4;
};

inline int reflect_coord(int c, int lim) {
    if (c < 0) return -c;
    if (c >= lim) return 2 * lim - 2 - c;
    return c;
}

inline float sample_bayer(device const ushort *bayer, int x, int y, constant GpuOfxParams &p) {
    int cx = reflect_coord(x, int(p.act_w));
    int cy = reflect_coord(y, int(p.act_h));
    return (float(bayer[uint(cy) * p.src_stride + uint(cx)]) - p.black_level) * p.inv_range;
}

inline float3 demosaic_malvar5x5(device const ushort *bayer, int x, int y, constant GpuOfxParams &p) {
    float c  = sample_bayer(bayer, x, y, p);
    float n1 = sample_bayer(bayer, x, y - 1, p), s1 = sample_bayer(bayer, x, y + 1, p);
    float w1 = sample_bayer(bayer, x - 1, y, p), e1 = sample_bayer(bayer, x + 1, y, p);
    float n2 = sample_bayer(bayer, x, y - 2, p), s2 = sample_bayer(bayer, x, y + 2, p);
    float w2 = sample_bayer(bayer, x - 2, y, p), e2 = sample_bayer(bayer, x + 2, y, p);
    float nw = sample_bayer(bayer, x - 1, y - 1, p), ne = sample_bayer(bayer, x + 1, y - 1, p);
    float sw = sample_bayer(bayer, x - 1, y + 1, p), se = sample_bayer(bayer, x + 1, y + 1, p);

    float r_raw, g_raw, b_raw;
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
    return float3(r_raw, g_raw, b_raw);
}

inline float linear_to_davinci_intermediate(float L) {
    if (L <= 0.00262409f) return L * 10.44426855f;
    return (log2(L + 0.0075f) + 7.0f) * 0.07329248f;
}

inline float linear_to_slog3(float x) {
    if (x >= 0.01125000f) {
        return (420.0f + log10((x + 0.01f) / (0.18f + 0.01f)) * 261.5f) / 1023.0f;
    }
    return (x * (171.2102946929f - 95.0f) / 0.01125000f + 95.0f) / 1023.0f;
}

inline float linear_to_acescct(float L) {
    if (L <= 0.0078125f) return 10.54023774f * L + 0.07290553f;
    return (log2(L) + 9.72f) / 17.52f;
}

inline float linear_to_scinetone(float x) {
    if (x <= 0.0f) return 0.0f;
    float compressed = (x * (1.0f + 0.14f * x)) / (1.0f + 0.86f * x);
    float g = (compressed < 0.0180539685f) ? (4.5f * compressed)
                                           : (1.0992968268f * pow(compressed, 0.45f) - 0.0992968268f);
    return (g <= 1.0f) ? (g * g * (3.0f - 2.0f * g) * 0.20f + g * 0.80f) : g;
}

inline float linear_to_rec709_soft(float x) {
    if (x <= 0.0f) return 0.0f;
    float xs = (x <= 0.80f) ? x : (0.80f + 0.40f * log(1.0f + (x - 0.80f) / 0.40f));
    if (xs < 0.0180539685f) return 4.5f * xs;
    return 1.0992968268f * pow(xs, 0.45f) - 0.0992968268f;
}

inline float apply_oetf(float x, uint cs, bool wb_pre) {
    if (cs == 0u) return linear_to_davinci_intermediate(max(-0.007f, x));
    if (cs == 1u) return linear_to_slog3(max(0.0f, x));
    if (cs == 2u) return linear_to_acescct(max(0.0f, x));
    if (cs == 3u) return wb_pre ? linear_to_scinetone(x) : linear_to_rec709_soft(x);
    return max(0.0f, x);
}

inline float3 apply_lut3d(
    float3 rgb,
    constant GpuOfxParams &p,
    texture3d<float, access::sample> lut_tex,
    sampler lut_samp)
{
    if ((p.flags & 4u) != 0u && p.lut_mix > 0.0f) {
        float3 dmin = float3(p.lut_dmin0, p.lut_dmin1, p.lut_dmin2);
        float3 dinv = float3(p.lut_dinv0, p.lut_dinv1, p.lut_dinv2);
        float3 uvw  = clamp((rgb - dmin) * dinv, 0.0f, 1.0f) * p.lut_scale + p.lut_bias;
        float3 graded = lut_tex.sample(lut_samp, uvw).rgb;
        return mix(rgb, graded, p.lut_mix);
    }
    return rgb;
}

kernel void SrawResolveDebayerKernel(
    device const ushort *bayer      [[buffer(0)]],
    device float4       *dst_rgba   [[buffer(1)]],
    constant GpuOfxParams &p        [[buffer(2)]],
    texture3d<float, access::sample> lut_tex [[texture(0)]],
    sampler lut_samp                [[sampler(0)]],
    uint2 gid                       [[thread_position_in_grid]])
{
    if (gid.x >= p.dst_w || gid.y >= p.dst_h) return;

    uint top_y = ((p.flags & 1u) != 0u) ? (p.dst_h - 1u - gid.y) : gid.y;
    float fx = p.offset_x + (float(gid.x) + 0.5f) * p.scale - 0.5f;
    float fy = p.offset_y + (float(top_y) + 0.5f) * p.scale - 0.5f;

    int sx = int(rint(fx));
    int sy = int(rint(fy));
    if (sx < 0 || sy < 0 || sx >= int(p.act_w) || sy >= int(p.act_h)) {
        dst_rgba[gid.y * p.dst_w + gid.x] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    float3 raw3 = demosaic_malvar5x5(bayer, sx, sy, p);
    float r_raw = raw3.x, g_raw = raw3.y, b_raw = raw3.z;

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

    bool wb_pre = ((p.flags & 8u) != 0u);
    float3 rgb = float3(
        apply_oetf(r, p.color_science, wb_pre),
        apply_oetf(g, p.color_science, wb_pre),
        apply_oetf(b, p.color_science, wb_pre));

    rgb = apply_lut3d(rgb, p, lut_tex, lut_samp);
    dst_rgba[gid.y * p.dst_w + gid.x] = float4(rgb, 1.0f);
}

kernel void SrawResolveFilterKernel(
    device const float4 *src_rgba   [[buffer(0)]],
    device float4       *dst_rgba   [[buffer(1)]],
    constant GpuOfxParams &p        [[buffer(2)]],
    texture3d<float, access::sample> lut_tex [[texture(0)]],
    sampler lut_samp                [[sampler(0)]],
    uint2 gid                       [[thread_position_in_grid]])
{
    if (gid.x >= p.dst_w || gid.y >= p.dst_h) return;
    uint idx = gid.y * p.dst_w + gid.x;
    float4 in_px = src_rgba[idx];
    float3 rgb = in_px.rgb * float3(p.rg * p.exp_gain, p.gg * p.exp_gain, p.bg * p.exp_gain);
    rgb = apply_lut3d(rgb, p, lut_tex, lut_samp);
    dst_rgba[idx] = float4(rgb, in_px.a);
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

inline ushort rd_u16_le(device const uchar *p) { return ushort(p[0]) | (ushort(p[1]) << 8); }
inline uint   rd_u24_le(device const uchar *p) { return uint(p[0]) | (uint(p[1]) << 8) | (uint(p[2]) << 16); }
inline uint   rd_u32_le(device const uchar *p) { return uint(p[0]) | (uint(p[1]) << 8) | (uint(p[2]) << 16) | (uint(p[3]) << 24); }
inline ulong  rd_u64_le(device const uchar *p) { return ulong(rd_u32_le(p)) | (ulong(rd_u32_le(p + 4)) << 32); }

kernel void sraw_unpack_raw16(
    device const uchar        *payload   [[buffer(0)]],
    device ushort             *out_bayer [[buffer(1)]],
    constant SrawUnpackParams &up        [[buffer(2)]],
    uint2                      gid       [[thread_position_in_grid]])
{
    uint cols_half = up.width >> 1;
    if (gid.x >= cols_half || gid.y >= up.rows_half) return;
    device const uchar *sp = payload + (ulong(gid.y) * cols_half + gid.x) * 8ul;
    device ushort *d0 = out_bayer + ulong(gid.y * 2u + 0u) * up.width + gid.x * 2u;
    device ushort *d1 = out_bayer + ulong(gid.y * 2u + 1u) * up.width + gid.x * 2u;
    d0[0] = rd_u16_le(sp + 0); d0[1] = rd_u16_le(sp + 2);
    d1[0] = rd_u16_le(sp + 4); d1[1] = rd_u16_le(sp + 6);
}

inline void msl_decode_rdc6_half64(
    thread const uchar  *half64,
    device ushort       *dst64,
    bool                 swap_ab,
    device const ushort *inv_compand,
    device const uchar  *imin_gather)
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
        ushort av = inv_compand[uint(ax2)], bv = inv_compand[uint(bx2)];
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
            ushort av = inv_compand[uint(a12 << 3)], bv = inv_compand[uint(g12[k] << 3)];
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
    for (int k = 0; k < 32; ++k) gx2[k] = clamp(b_b14_x2 + int(vb32[gb[k]]) * b_scale, 0, 32768);
    for (int k = 0; k < 32; ++k) {
        int ga_v = (!swap_ab) ? ((k > 0)  ? ((gx2[k - 1] + gx2[k]) >> 1) : gx2[0])
                              : ((k < 31) ? ((gx2[k] + gx2[k + 1]) >> 1) : gx2[31]);
        g_at_a[k] = ga_v;
        gmin = min(gmin, ga_v); gmax = max(gmax, ga_v);
    }
    int gsplit = (gmin + gmax) >> 1;
    uint base_q = (a_scale <= 8) ? 96u : (a_scale <= 16) ? 64u : (a_scale <= 32) ? 32u : (a_scale <= 64) ? 10u : (a_scale <= 128) ? 3u : 1u;

    long lg = 0, ld = 0, lw = 0, hg = 0, hd = 0, hw = 0;
    for (int k = 0; k < 32; ++k) {
        uchar ai = ga[k];
        int a_mid = (ai == 31u) ? clamp(a_b14_x2, 0, 32768)
                                : clamp(a_b14_x2 + int(qa_mid[ai]) * a_scale, 0, 32768);
        int w = (ai == 31u) ? 96 : int(((((ai & 7u) == 0u) ? 1u : 3u) * base_q) / 3u + 1u);
        int diff = a_mid - g_at_a[k];
        if (g_at_a[k] <= gsplit) { lg += long(g_at_a[k]) * w; ld += long(diff) * w; lw += w; }
        else                     { hg += long(g_at_a[k]) * w; hd += long(diff) * w; hw += w; }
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
                qa_lo[idx] = hi_half ? 64u : 0u; qa_hi[idx] = hi_half ? 127u : 63u; qa_mid[idx] = hi_half ? 96u : 32u;
            } else {
                qa_lo[idx] = uchar(code * 32u); qa_hi[idx] = uchar(code * 32u + 31u); qa_mid[idx] = uchar(code * 32u + 16u);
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
        int bx2 = g_x2[k], ax2 = a_mid[k];
        uchar ai = u_ga[k];
        if (ai == 31u) {
            ax2 = a_lo[k];
        } else {
            int half_bin = (a_hi[k] - a_lo[k]) >> 1;
            bool is_1bit = ((ai & 7u) == 0u);
            if (a_scale <= 12) {
                if (is_1bit && a_scale >= 6) {
                    int kL = (k > 0) ? (k - 1) : (k + 1), kR = (k < 31) ? (k + 1) : (k - 1);
                    ax2 = clamp(g_at_a[k] + ((local_diff[kL] + local_diff[kR]) >> 1), a_lo[k], a_hi[k]);
                }
            } else if (half_bin >= 200) {
                int gp = g_at_a[k];
                float w_tot = 0.0f, d_tot = 0.0f;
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
                            d_tot += wm * float(md); w_tot += wm;
                        }
                    }
                }
                int r0 = max(0, int(rh) - 8), r1 = min(int(rows_half) - 1, int(rh) + 8);
                int c0 = max(0, int(ct) - 2), c1 = min(int(cols_tile) - 1, int(ct) + 2);
                for (int nr = r0; nr <= r1; ++nr) {
                    float wy = 1.0f / (1.0f + 0.30f * float(abs(nr - int(rh))));
                    for (int nc = c0; nc <= c1; ++nc) {
                        float wx = 1.0f / (1.0f + 0.75f * float(abs(nc - int(ct))));
                        MslRdc4Bucket ns = sgrid[ulong(nr) * cols_tile + uint(nc)];
                        int dg0 = abs(int(ns.lo_g_x2) - gp);
                        if (dg0 < 3200) {
                            float wl = 1.0f - float(dg0) * (1.0f / 3200.0f);
                            float w = float(ns.lo_w) * wy * wx * wl * wl;
                            d_tot += w * float(ns.lo_diff_x2); w_tot += w;
                        }
                        int dg1 = abs(int(ns.hi_g_x2) - gp);
                        if (dg1 < 3200) {
                            float wl = 1.0f - float(dg1) * (1.0f / 3200.0f);
                            float w = float(ns.hi_w) * wy * wx * wl * wl;
                            d_tot += w * float(ns.hi_diff_x2); w_tot += w;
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
        ushort av = inv_compand[uint(ax2)], bv = inv_compand[uint(bx2)];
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
    if (avail < 5u) { glo = gmid = ghi = 0; dc = 0; bm_out = 0u; cm_out = 0u; return; }
    uchar mb = in[0];
    if (rdc7_msl_half_len(mb) > avail) { glo = gmid = ghi = 0; dc = 0; bm_out = 0u; cm_out = 0u; return; }
    uint b_mode = mb & 7u, b_sh_hi = (mb >> 3) & 1u, c_mode = (mb >> 4) & 3u;
    bm_out = uchar(b_mode); cm_out = uchar(c_mode);
    uint pos = 1u;
    if (b_mode == 0u) {
        glo = gmid = ghi = clamp(int(rd_u16_le(in + 1u)) << 1, 0, 32768);
        pos = 3u;
    } else if (b_mode <= 4u) {
        uint bh = rd_u24_le(in + 1u);
        uint b_imin = bh & 31u, b_step = (bh >> 19) & 0xFu;
        int  b_x2 = int(((bh >> 5) & 0x3FFFu) << 1), b_sc = kMslScale14X2[b_step];
        uint b_sub_sh = ((bh >> 23) & 1u) | (b_sh_hi << 1);
        uint bi = imin_gather[b_imin * 32u + k];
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
            glo = clamp(b_x2 + int(vlo) * b_sc, 0, 32768);
            gmid = clamp(b_x2 + int(vmd) * b_sc, 0, 32768);
            ghi = clamp(b_x2 + int(vhi) * b_sc, 0, 32768);
        }
        pos = 4u + (b_mode == 1u ? 4u : (b_mode == 2u ? 8u : (b_mode == 3u ? 12u : 16u)));
    } else {
        uint s = k >> 3, j = k & 7u;
        uint sh = uint((rd_u64_le(in + 1u) >> (s * 16u)) & 0xFFFFul);
        int b12 = min(4095, int(sh & 0xFFFu) + int((rd_u24_le(in + 9u + s * 3u) >> (j * 3u)) & 7u) * kMslGStep7[(sh >> 12) & 0xFu]);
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
        dc = cmin + int((pk32 >> k) & 1u) * kMslCStep1[(chdr >> 12) & 0xFu];
    } else {
        uint s = k >> 4, j = k & 15u;
        uint sh = (rd_u32_le(in + pos) >> (s * 16u)) & 0xFFFFu;
        int cmin = int(sh & 0xFFFu); if (cmin & 0x800) cmin -= 4096;
        dc = cmin + int((rd_u32_le(in + pos + 4u + s * 4u) >> (j * 2u)) & 3u) * kMslCStep3[(sh >> 12) & 0xFu];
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

    threadgroup uint   tg_off0[128], tg_off1[128];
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

        tg_gr[k] = gmid0; tg_gb[k] = gmid1;
        threadgroup_barrier(mem_flags::mem_threadgroup);

        int hb0 = (ghi0 - glo0) >> 1;
        if (bm0 >= 1u && bm0 <= 2u && hb0 >= 8) {
            int vp = (tg_gb[k] + tg_gb[min(k + 1u, 31u)] + 1) >> 1;
            int hp = (tg_gr[k > 0u ? (k - 1u) : 0u] + 2 * tg_gr[k] + tg_gr[min(k + 1u, 31u)] + 2) >> 2;
            gmid0 = clamp((abs(vp - tg_gr[k]) <= hb0 + 120) ? ((vp + hp + 1) >> 1) : hp, glo0, ghi0);
        }
        int hb1 = (ghi1 - glo1) >> 1;
        if (bm1 >= 1u && bm1 <= 2u && hb1 >= 8) {
            int vp = (tg_gr[k > 0u ? (k - 1u) : 0u] + tg_gr[k] + 1) >> 1;
            int hp = (tg_gb[k > 0u ? (k - 1u) : 0u] + 2 * tg_gb[k] + tg_gb[min(k + 1u, 31u)] + 2) >> 2;
            gmid1 = clamp((abs(vp - tg_gb[k]) <= hb1 + 120) ? ((vp + hp + 1) >> 1) : hp, glo1, ghi1);
        }

        d0[ct * 64u + k * 2u + 0u] = ushort(short(dc0));
        d0[ct * 64u + k * 2u + 1u] = ushort(gmid0);
        d1[ct * 64u + k * 2u + 0u] = ushort(gmid1);
        d1[ct * 64u + k * 2u + 1u] = ushort(short(dc1));

        if (k == 0u) {
            tg_g0_L[ct] = ushort(gmid0); tg_g1_L[ct] = ushort(gmid1);
            tg_dc0_L[ct] = short(dc0);   tg_dc1_L[ct] = short(dc1);
            tg_bm0[ct] = bm0; tg_bm1[ct] = bm1; tg_cm0[ct] = cm0; tg_cm1[ct] = cm1;
        }
        if (k == 31u) {
            tg_g0_R[ct] = ushort(gmid0); tg_g1_R[ct] = ushort(gmid1);
            tg_dc0_R[ct] = short(dc0);   tg_dc1_R[ct] = short(dc1);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    if (k == 0u) {
        for (uint ct = 0u; ct < up.cols_tile; ++ct) {
            if (tg_bm0[ct] == 0u) {
                int g_cur = int(tg_g0_L[ct]);
                int g_L_nb = (ct > 0u) ? int(tg_g0_R[ct - 1u]) : g_cur;
                int g_R_nb = (ct + 1u < up.cols_tile) ? int(tg_g0_L[ct + 1u]) : g_cur;
                bool smL = (ct > 0u && abs(g_L_nb - g_cur) <= 320);
                bool smR = (ct + 1u < up.cols_tile && abs(g_R_nb - g_cur) <= 320);
                if (smL || smR) {
                    int eL = smL ? ((g_L_nb + g_cur + 1) >> 1) : g_cur;
                    int eR = smR ? ((g_R_nb + g_cur + 1) >> 1) : g_cur;
                    tg_g0_sm[ct] = 1u; tg_g0_eL[ct] = ushort(eL); tg_g0_eR[ct] = ushort(eR);
                    tg_g0_L[ct] = ushort(clamp(eL + (((g_cur - eL) * 1 + 16) >> 5), 0, 32768));
                    tg_g0_R[ct] = ushort(clamp(g_cur + (((eR - g_cur) * 31 + 16) >> 5), 0, 32768));
                } else tg_g0_sm[ct] = 0u;
            } else tg_g0_sm[ct] = 0u;

            if (tg_bm1[ct] == 0u) {
                int g_cur = int(tg_g1_L[ct]);
                int g_L_nb = (ct > 0u) ? int(tg_g1_R[ct - 1u]) : g_cur;
                int g_R_nb = (ct + 1u < up.cols_tile) ? int(tg_g1_L[ct + 1u]) : g_cur;
                bool smL = (ct > 0u && abs(g_L_nb - g_cur) <= 320);
                bool smR = (ct + 1u < up.cols_tile && abs(g_R_nb - g_cur) <= 320);
                if (smL || smR) {
                    int eL = smL ? ((g_L_nb + g_cur + 1) >> 1) : g_cur;
                    int eR = smR ? ((g_R_nb + g_cur + 1) >> 1) : g_cur;
                    tg_g1_sm[ct] = 1u; tg_g1_eL[ct] = ushort(eL); tg_g1_eR[ct] = ushort(eR);
                    tg_g1_L[ct] = ushort(clamp(eL + (((g_cur - eL) * 1 + 16) >> 5), 0, 32768));
                    tg_g1_R[ct] = ushort(clamp(g_cur + (((eR - g_cur) * 31 + 16) >> 5), 0, 32768));
                } else tg_g1_sm[ct] = 0u;
            } else tg_g1_sm[ct] = 0u;
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint ct = 0u; ct < up.cols_tile; ++ct) {
        int dc0 = int(short(d0[ct * 64u + k * 2u + 0u])), g0 = int(d0[ct * 64u + k * 2u + 1u]);
        int g1  = int(d1[ct * 64u + k * 2u + 0u]),        dc1 = int(short(d1[ct * 64u + k * 2u + 1u]));

        if (tg_g0_sm[ct] != 0u) {
            int g_cur = g0, eL = int(tg_g0_eL[ct]), eR = int(tg_g0_eR[ct]);
            g0 = (k < 16u) ? clamp(eL + (((g_cur - eL) * (2 * int(k) + 1) + 16) >> 5), 0, 32768)
                           : clamp(g_cur + (((eR - g_cur) * (2 * (int(k) - 16) + 1) + 16) >> 5), 0, 32768);
        }
        if (tg_g1_sm[ct] != 0u) {
            int g_cur = g1, eL = int(tg_g1_eL[ct]), eR = int(tg_g1_eR[ct]);
            g1 = (k < 16u) ? clamp(eL + (((g_cur - eL) * (2 * int(k) + 1) + 16) >> 5), 0, 32768)
                           : clamp(g_cur + (((eR - g_cur) * (2 * (int(k) - 16) + 1) + 16) >> 5), 0, 32768);
        }
        tg_gr[k] = g0; tg_gb[k] = g1;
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
                dc0 = (k < 16u) ? (eL + (((dc_cur - eL) * (2 * int(k) + 1)) >> 5))
                                : (dc_cur + (((eR - dc_cur) * (2 * (int(k) - 16) + 1)) >> 5));
            }
        }
        if (tg_cm1[ct] == 0u) {
            int dc_cur = int(tg_dc1_L[ct]);
            bool smL = (ct > 0u && abs(int(tg_dc1_R[ct - 1u]) - dc_cur) <= 48);
            bool smR = (ct + 1u < up.cols_tile && abs(int(tg_dc1_L[ct + 1u]) - dc_cur) <= 48);
            if (smL || smR) {
                int eL = smL ? ((int(tg_dc1_R[ct - 1u]) + dc_cur) >> 1) : dc_cur;
                int eR = smR ? ((int(tg_dc1_L[ct + 1u]) + dc_cur) >> 1) : dc_cur;
                dc1 = (k < 16u) ? (eL + (((dc_cur - eL) * (2 * int(k) + 1)) >> 5))
                                : (dc_cur + (((eR - dc_cur) * (2 * (int(k) - 16) + 1)) >> 5));
            }
        }

        d0[ct * 64u + k * 2u + 0u] = inv_compand[uint(clamp(ga0 + dc0 * 8, 0, 32768))];
        d0[ct * 64u + k * 2u + 1u] = inv_compand[uint(g0)];
        d1[ct * 64u + k * 2u + 0u] = inv_compand[uint(g1)];
        d1[ct * 64u + k * 2u + 1u] = inv_compand[uint(clamp(ga1 + dc1 * 8, 0, 32768))];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
}
)MSL";

struct SrawUnpackParams {
    uint32_t width;
    uint32_t height;
    uint32_t rows_half;
    uint32_t cols_tile;
    uint32_t payload_len;
    uint32_t raw_fmt;
};

struct BayerGpuSlot {
    id<MTLBuffer>        buf      = nil;
    size_t               cap      = 0;
    uint64_t             key      = 0;
    uint64_t             last_use = 0;
    uint32_t             width    = 0;
    uint32_t             height   = 0;
    id<MTLCommandBuffer> last_cmd = nil;
};

struct PerDeviceMetalContext {
    id<MTLDevice>               device                = nil;
    id<MTLComputePipelineState> debayer_pso           = nil;
    id<MTLComputePipelineState> filter_pso            = nil;
    id<MTLComputePipelineState> pso_unpack_raw16      = nil;
    id<MTLComputePipelineState> pso_unpack_rdc6       = nil;
    id<MTLComputePipelineState> pso_unpack_rdc5       = nil;
    id<MTLComputePipelineState> pso_unpack_rdc4_sum   = nil;
    id<MTLComputePipelineState> pso_unpack_rdc4_bilat = nil;
    id<MTLComputePipelineState> pso_unpack_rdc7       = nil;
    id<MTLBuffer>               inv_compand_buf       = nil;
    id<MTLBuffer>               imin_gather_buf       = nil;
    id<MTLBuffer>               comp_buf              = nil;
    size_t                      comp_cap              = 0;
    id<MTLBuffer>               rdc4_sum_buf          = nil;
    size_t                      rdc4_sum_cap          = 0;
    id<MTLSamplerState>         lut_sampler           = nil;
    id<MTLTexture>              dummy_lut_tex         = nil;
    id<MTLTexture>              lut_tex               = nil;
    std::string                 lut_path;
    time_t                      lut_mtime             = 0;
    uint32_t                    lut_size              = 0;

    BayerGpuSlot                bayer_slots[8];
    uint64_t                    use_clock             = 0;
};

static std::mutex g_metal_mtx;
static std::unordered_map<void *, std::shared_ptr<PerDeviceMetalContext>> g_device_map;

static std::shared_ptr<PerDeviceMetalContext> get_or_create_metal_ctx(id<MTLDevice> dev) {
    if (!dev) return nullptr;
    void *key = (__bridge void *)dev;
    std::lock_guard<std::mutex> lk(g_metal_mtx);
    auto it = g_device_map.find(key);
    if (it != g_device_map.end()) return it->second;

    NSError *err = nil;
    MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
    id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:kResolveOfxMetalSrc]
                                           options:opts
                                             error:&err];
    if (!lib) return nullptr;

    auto make_pso = [&](NSString *name) -> id<MTLComputePipelineState> {
        id<MTLFunction> fn = [lib newFunctionWithName:name];
        if (!fn) return nil;
        NSError *perr = nil;
        return [dev newComputePipelineStateWithFunction:fn error:&perr];
    };

    id<MTLComputePipelineState> pso_debayer   = make_pso(@"SrawResolveDebayerKernel");
    id<MTLComputePipelineState> pso_filter    = make_pso(@"SrawResolveFilterKernel");
    id<MTLComputePipelineState> pso_u_raw16   = make_pso(@"sraw_unpack_raw16");
    id<MTLComputePipelineState> pso_u_rdc6    = make_pso(@"sraw_unpack_rdc6");
    id<MTLComputePipelineState> pso_u_rdc5    = make_pso(@"sraw_unpack_rdc5");
    id<MTLComputePipelineState> pso_u_rdc4_s  = make_pso(@"sraw_unpack_rdc4_sum");
    id<MTLComputePipelineState> pso_u_rdc4_b  = make_pso(@"sraw_unpack_rdc4_bilateral");
    id<MTLComputePipelineState> pso_u_rdc7    = make_pso(@"sraw_unpack_rdc7");
    if (!pso_debayer || !pso_filter || !pso_u_raw16 || !pso_u_rdc6 ||
        !pso_u_rdc5 || !pso_u_rdc4_s || !pso_u_rdc4_b || !pso_u_rdc7) {
        return nullptr;
    }

    const sraw::RdcTables &rt = sraw::rdc_tables();
    id<MTLBuffer> inv_buf = [dev newBufferWithBytes:rt.inv_compand_u16 length:sizeof(rt.inv_compand_u16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> gat_buf = [dev newBufferWithBytes:rt.imin_gather length:sizeof(rt.imin_gather) options:MTLResourceStorageModeShared];
    if (!inv_buf || !gat_buf) return nullptr;

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter    = MTLSamplerMinMagFilterLinear;
    sd.magFilter    = MTLSamplerMinMagFilterLinear;
    sd.mipFilter    = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.normalizedCoordinates = YES;
    id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

    MTLTextureDescriptor *td = [[MTLTextureDescriptor alloc] init];
    td.textureType = MTLTextureType3D;
    td.pixelFormat = MTLPixelFormatRGBA16Float;
    td.width       = 2;
    td.height      = 2;
    td.depth       = 2;
    td.mipmapLevelCount = 1;
    td.usage       = MTLTextureUsageShaderRead;
    id<MTLTexture> dummy_tex = [dev newTextureWithDescriptor:td];
    if (dummy_tex) {
        uint16_t zeros[2 * 2 * 2 * 4] = {0};
        [dummy_tex replaceRegion:MTLRegionMake3D(0, 0, 0, 2, 2, 2)
                     mipmapLevel:0
                           slice:0
                       withBytes:zeros
                     bytesPerRow:2 * 8
                   bytesPerImage:2 * 2 * 8];
    }
    if (!samp || !dummy_tex) return nullptr;

    auto ctx = std::make_shared<PerDeviceMetalContext>();
    ctx->device                = dev;
    ctx->debayer_pso           = pso_debayer;
    ctx->filter_pso            = pso_filter;
    ctx->pso_unpack_raw16      = pso_u_raw16;
    ctx->pso_unpack_rdc6       = pso_u_rdc6;
    ctx->pso_unpack_rdc5       = pso_u_rdc5;
    ctx->pso_unpack_rdc4_sum   = pso_u_rdc4_s;
    ctx->pso_unpack_rdc4_bilat = pso_u_rdc4_b;
    ctx->pso_unpack_rdc7       = pso_u_rdc7;
    ctx->inv_compand_buf       = inv_buf;
    ctx->imin_gather_buf       = gat_buf;
    ctx->lut_sampler           = samp;
    ctx->dummy_lut_tex         = dummy_tex;
    g_device_map[key]          = ctx;
    return ctx;
}

static id<MTLTexture> prepare_lut_texture_locked(
    PerDeviceMetalContext &ctx,
    const std::shared_ptr<const sraw::CubeLut3D> &lut,
    GpuOfxParams &gp)
{
    if (!lut || !lut->valid || lut->size < 2U || gp.lut_mix <= 0.0f) {
        return ctx.dummy_lut_tex;
    }
    if (!ctx.lut_tex || ctx.lut_size != lut->size || ctx.lut_mtime != lut->mtime || ctx.lut_path != lut->path) {
        MTLTextureDescriptor *td = [[MTLTextureDescriptor alloc] init];
        td.textureType = MTLTextureType3D;
        td.pixelFormat = MTLPixelFormatRGBA16Float;
        td.width       = lut->size;
        td.height      = lut->size;
        td.depth       = lut->size;
        td.mipmapLevelCount = 1;
        td.usage       = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [ctx.device newTextureWithDescriptor:td];
        if (!tex) return ctx.dummy_lut_tex;

        std::vector<uint16_t> fp16(lut->rgba.size());
        for (size_t i = 0; i < lut->rgba.size(); ++i) {
            fp16[i] = float32_to_fp16_bits(lut->rgba[i]);
        }
        const NSUInteger row_bytes = static_cast<NSUInteger>(lut->size) * 4U * sizeof(uint16_t);
        const NSUInteger img_bytes = row_bytes * static_cast<NSUInteger>(lut->size);
        [tex replaceRegion:MTLRegionMake3D(0, 0, 0, lut->size, lut->size, lut->size)
               mipmapLevel:0
                     slice:0
                 withBytes:fp16.data()
               bytesPerRow:row_bytes
             bytesPerImage:img_bytes];

        ctx.lut_tex   = tex;
        ctx.lut_path  = lut->path;
        ctx.lut_mtime = lut->mtime;
        ctx.lut_size  = lut->size;
    }

    const float n = static_cast<float>(lut->size);
    gp.flags    |= 4U;
    gp.lut_scale = (n - 1.0f) / n;
    gp.lut_bias  = 0.5f / n;
    gp.lut_dmin0 = lut->domain_min[0];
    gp.lut_dmin1 = lut->domain_min[1];
    gp.lut_dmin2 = lut->domain_min[2];
    auto safe_inv = [](float lo, float hi) -> float {
        float span = hi - lo;
        return (std::fabs(span) > 1e-6f) ? (1.0f / span) : 1.0f;
    };
    gp.lut_dinv0 = safe_inv(lut->domain_min[0], lut->domain_max[0]);
    gp.lut_dinv1 = safe_inv(lut->domain_min[1], lut->domain_max[1]);
    gp.lut_dinv2 = safe_inv(lut->domain_min[2], lut->domain_max[2]);
    return ctx.lut_tex;
}

} // namespace

void compute_resolve_color_matrix_and_gains(
    const OfxRenderParams &p,
    float &out_rg,
    float &out_gg,
    float &out_bg,
    float &out_exp_gain,
    float &out_hl_rec,
    float out_matrix[9])
{
    float base_k   = static_cast<float>((p.clip_wb_kelvin >= 2000U && p.clip_wb_kelvin <= 12000U) ? p.clip_wb_kelvin : 5500U);
    float target_k = p.use_as_shot_wb ? base_k : std::clamp(p.wb_kelvin, 2000.0f, 12000.0f);
    float tint     = p.use_as_shot_wb ? std::clamp(p.clip_wb_tint, -100.0f, 100.0f) : std::clamp(p.wb_tint, -100.0f, 100.0f);
    float tint_g   = std::exp2(-tint / 300.0f);

    float rg = 1.0f, gg = 1.0f, bg = 1.0f;
    if (p.wb_premultiplied) {
        sraw::compute_camlv_wb_gains(target_k, tint, rg, gg, bg);
    } else {
        sraw::compute_wb_gains(static_cast<uint32_t>(target_k + 0.5f), rg, gg, bg);
        rg /= tint_g;
        bg /= tint_g;
    }

    float base_iso  = static_cast<float>((p.clip_iso >= 40U && p.clip_iso <= 409600U) ? p.clip_iso : 800U);
    float rated_iso = (p.clip_exposure_index >= 40U && p.clip_exposure_index <= 409600U)
                          ? static_cast<float>(p.clip_exposure_index)
                          : base_iso;
    float desired_iso = (p.target_iso >= 40U && p.target_iso <= 409600U)
                            ? static_cast<float>(p.target_iso)
                            : rated_iso;
    float iso_gain = desired_iso / base_iso;
    float sensor_headroom = p.wb_premultiplied ? sraw::kSonySensorBaseLinearScale : 1.0f;

    out_rg       = rg;
    out_gg       = gg;
    out_bg       = bg;
    out_exp_gain = sensor_headroom * iso_gain * std::exp2(std::clamp(p.exposure_ev, -6.0f, 6.0f));
    out_hl_rec   = std::clamp(p.highlight_rec, 0.0f, 1.0f);

    const float *sg3_mtx = p.wb_premultiplied ? kMtxSensorPostWbToSGamut3Cine : kMtxSensorToSGamut3Cine;
    const float *r709_mtx = p.wb_premultiplied ? kMtxSensorPostWbToRec709 : kMtxSensorToRec709;

    switch (p.color_science) {
        case CS_DAVINCI_WG_INTERMEDIATE:
            mul3x3(kMtxSGamut3CineToDaVinciWG, sg3_mtx, out_matrix);
            break;
        case CS_ACESCCT_AP1:
            mul3x3(kMtxSGamut3CineToACESAP1, sg3_mtx, out_matrix);
            break;
        case CS_REC709_SOFT:
            std::memcpy(out_matrix, r709_mtx, 9 * sizeof(float));
            break;
        case CS_SLOG3_SGAMUT3_CINE:
        case CS_LINEAR_SGAMUT3_CINE:
        default:
            std::memcpy(out_matrix, sg3_mtx, 9 * sizeof(float));
            break;
    }
}

bool render_bayer_to_ofx_metal(
    void *p_MetalCmdQ,
    const uint16_t *bayer,
    void *p_DstMetalBuffer,
    const OfxRenderParams &params)
{
    if (!p_MetalCmdQ || !bayer || !p_DstMetalBuffer ||
        params.dst_w == 0 || params.dst_h == 0 || params.act_w < 4 || params.act_h < 4) {
        return false;
    }

    @autoreleasepool {
        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)p_MetalCmdQ;
        id<MTLDevice> dev = queue.device;
        auto ctx = get_or_create_metal_ctx(dev);
        if (!ctx) return false;

        id<MTLBuffer> dst_buf = (__bridge id<MTLBuffer>)p_DstMetalBuffer;
        if (!dst_buf) return false;

        float rg, gg, bg, exp_gain, hl_rec, mtx[9];
        compute_resolve_color_matrix_and_gains(params, rg, gg, bg, exp_gain, hl_rec, mtx);
        FramingTransform ft = compute_framing(params.act_w, params.act_h, params.dst_w, params.dst_h, params.framing);
        auto lut = load_lut_cached(params.lut_path, params.lut_intensity);

        GpuOfxParams gp{};
        gp.src_stride    = params.src_stride;
        gp.act_w         = params.act_w;
        gp.act_h         = params.act_h;
        gp.dst_w         = params.dst_w;
        gp.dst_h         = params.dst_h;
        gp.color_science = static_cast<uint32_t>(params.color_science);
        gp.flags         = (params.flip_vertical ? 0U : 1U) | (ft.is_1to1 ? 2U : 0U) | (params.wb_premultiplied ? 8U : 0U);
        gp.black_level   = static_cast<float>(params.black_level);
        gp.inv_range     = 1.0f / std::max(1.0f, static_cast<float>(params.white_level) - static_cast<float>(params.black_level));
        gp.rg            = rg;
        gp.gg            = gg;
        gp.bg            = bg;
        gp.exp_gain      = exp_gain;
        gp.hl_rec        = hl_rec;
        gp.lut_mix       = lut ? std::clamp(params.lut_intensity, 0.0f, 1.0f) : 0.0f;
        gp.scale         = ft.scale;
        gp.offset_x      = ft.offset_x;
        gp.offset_y      = ft.offset_y;
        gp.m00 = mtx[0]; gp.m01 = mtx[1]; gp.m02 = mtx[2];
        gp.m10 = mtx[3]; gp.m11 = mtx[4]; gp.m12 = mtx[5];
        gp.m20 = mtx[6]; gp.m21 = mtx[7]; gp.m22 = mtx[8];

        size_t bayer_bytes = static_cast<size_t>(params.src_stride) * params.act_h * sizeof(uint16_t);
        id<MTLBuffer> src_bayer_buf = nil;
        id<MTLTexture> lut_tex = nil;
        uint32_t chosen_slot = 0;

        {
            std::lock_guard<std::mutex> lk(g_metal_mtx);
            int hit = -1;
            if (params.cache_key != 0) {
                for (int i = 0; i < 8; ++i) {
                    if (ctx->bayer_slots[i].buf &&
                        ctx->bayer_slots[i].cap >= bayer_bytes &&
                        ctx->bayer_slots[i].key == params.cache_key) {
                        hit = i;
                        break;
                    }
                }
            }
            if (hit >= 0) {
                chosen_slot = static_cast<uint32_t>(hit);
                ctx->bayer_slots[chosen_slot].last_use = ++ctx->use_clock;
                src_bayer_buf = ctx->bayer_slots[chosen_slot].buf;
            } else {
                uint32_t victim = 0;
                uint64_t oldest = UINT64_MAX;
                for (uint32_t i = 0; i < 8; ++i) {
                    if (!ctx->bayer_slots[i].buf) { victim = i; break; }
                    if (ctx->bayer_slots[i].last_use < oldest) {
                        oldest = ctx->bayer_slots[i].last_use;
                        victim = i;
                    }
                }
                chosen_slot = victim;
                BayerGpuSlot &slot = ctx->bayer_slots[chosen_slot];
                if (slot.last_cmd) {
                    [slot.last_cmd waitUntilCompleted];
                    slot.last_cmd = nil;
                }
                if (!slot.buf || slot.cap < bayer_bytes) {
                    slot.buf = [dev newBufferWithLength:bayer_bytes options:MTLResourceStorageModeShared];
                    slot.cap = slot.buf ? bayer_bytes : 0;
                }
                if (!slot.buf) return false;
                std::memcpy([slot.buf contents], bayer, bayer_bytes);
                slot.key      = params.cache_key;
                slot.last_use = ++ctx->use_clock;
                slot.width    = params.src_stride;
                slot.height   = params.act_h;
                src_bayer_buf = slot.buf;
            }
            lut_tex = prepare_lut_texture_locked(*ctx, lut, gp);
        }

        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        if (!cmd) return false;
        cmd.label = @"SRAWStudioDebayer";

        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx->debayer_pso];
        [enc setBuffer:src_bayer_buf offset:0 atIndex:0];
        [enc setBuffer:dst_buf offset:0 atIndex:1];
        [enc setBytes:&gp length:sizeof(gp) atIndex:2];
        [enc setTexture:lut_tex atIndex:0];
        [enc setSamplerState:ctx->lut_sampler atIndex:0];

        MTLSize tg = MTLSizeMake(16, 16, 1);
        MTLSize ng = MTLSizeMake((params.dst_w + 15U) / 16U, (params.dst_h + 15U) / 16U, 1);
        [enc dispatchThreadgroups:ng threadsPerThreadgroup:tg];
        [enc endEncoding];
        {
            std::lock_guard<std::mutex> lk(g_metal_mtx);
            ctx->bayer_slots[chosen_slot].last_cmd = cmd;
        }
        [cmd commit];
        if (params.cache_key == 0) {
            [cmd waitUntilCompleted];
        }
        return true;
    }
}

bool render_compressed_to_ofx_metal(
    void *p_MetalCmdQ,
    int fd,
    uint64_t payload_file_off,
    uint32_t payload_len,
    uint32_t raw_fmt,
    uint32_t width,
    uint32_t height,
    void *p_DstMetalBuffer,
    const OfxRenderParams &params)
{
    if (!p_MetalCmdQ || !p_DstMetalBuffer || width < 4 || height < 4 ||
        (width & 1U) != 0U || (height & 1U) != 0U ||
        params.dst_w == 0 || params.dst_h == 0 || params.act_w < 4 || params.act_h < 4) {
        return false;
    }
    if (raw_fmt == 7U && (width / 64U) > 128U) return false;

    @autoreleasepool {
        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)p_MetalCmdQ;
        id<MTLDevice> dev = queue.device;
        auto ctx = get_or_create_metal_ctx(dev);
        if (!ctx) return false;

        id<MTLBuffer> dst_buf = (__bridge id<MTLBuffer>)p_DstMetalBuffer;
        if (!dst_buf) return false;

        float rg, gg, bg, exp_gain, hl_rec, mtx[9];
        compute_resolve_color_matrix_and_gains(params, rg, gg, bg, exp_gain, hl_rec, mtx);
        FramingTransform ft = compute_framing(params.act_w, params.act_h, params.dst_w, params.dst_h, params.framing);
        auto lut = load_lut_cached(params.lut_path, params.lut_intensity);

        GpuOfxParams gp{};
        gp.src_stride    = width;
        gp.act_w         = params.act_w;
        gp.act_h         = params.act_h;
        gp.dst_w         = params.dst_w;
        gp.dst_h         = params.dst_h;
        gp.color_science = static_cast<uint32_t>(params.color_science);
        gp.flags         = (params.flip_vertical ? 0U : 1U) | (ft.is_1to1 ? 2U : 0U) | (params.wb_premultiplied ? 8U : 0U);
        gp.black_level   = static_cast<float>(params.black_level);
        gp.inv_range     = 1.0f / std::max(1.0f, static_cast<float>(params.white_level) - static_cast<float>(params.black_level));
        gp.rg            = rg;
        gp.gg            = gg;
        gp.bg            = bg;
        gp.exp_gain      = exp_gain;
        gp.hl_rec        = hl_rec;
        gp.lut_mix       = lut ? std::clamp(params.lut_intensity, 0.0f, 1.0f) : 0.0f;
        gp.scale         = ft.scale;
        gp.offset_x      = ft.offset_x;
        gp.offset_y      = ft.offset_y;
        gp.m00 = mtx[0]; gp.m01 = mtx[1]; gp.m02 = mtx[2];
        gp.m10 = mtx[3]; gp.m11 = mtx[4]; gp.m12 = mtx[5];
        gp.m20 = mtx[6]; gp.m21 = mtx[7]; gp.m22 = mtx[8];

        const size_t bayer_bytes = static_cast<size_t>(width) * height * sizeof(uint16_t);
        const uint32_t rows_half = height / 2U;
        const uint32_t cols_tile = width / 64U;

        std::lock_guard<std::mutex> lk(g_metal_mtx);
        int hit = -1;
        if (params.cache_key != 0ULL) {
            for (int i = 0; i < 8; ++i) {
                if (ctx->bayer_slots[i].buf &&
                    ctx->bayer_slots[i].cap >= bayer_bytes &&
                    ctx->bayer_slots[i].width == width &&
                    ctx->bayer_slots[i].height == height &&
                    ctx->bayer_slots[i].key == params.cache_key) {
                    hit = i;
                    break;
                }
            }
        }

        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        if (!cmd) return false;
        cmd.label = @"SRAWStudioUnpackDebayer";

        uint32_t chosen_slot = 0;
        id<MTLBuffer> src_bayer_buf = nil;
        if (hit >= 0) {
            chosen_slot = static_cast<uint32_t>(hit);
            ctx->bayer_slots[chosen_slot].last_use = ++ctx->use_clock;
            src_bayer_buf = ctx->bayer_slots[chosen_slot].buf;
        } else {
            if (fd < 0 || payload_len == 0U) return false;
            if (ctx->bayer_slots[0].last_cmd) {
                // Wait only on the specific victim slot + comp_buf reuse
            }
            uint32_t victim = 0;
            uint64_t oldest = UINT64_MAX;
            for (uint32_t i = 0; i < 8; ++i) {
                if (!ctx->bayer_slots[i].buf) { victim = i; break; }
                if (ctx->bayer_slots[i].last_use < oldest) {
                    oldest = ctx->bayer_slots[i].last_use;
                    victim = i;
                }
            }
            chosen_slot = victim;
            BayerGpuSlot &slot = ctx->bayer_slots[chosen_slot];
            if (slot.last_cmd) {
                [slot.last_cmd waitUntilCompleted];
                slot.last_cmd = nil;
            }
            if (!ctx->comp_buf || ctx->comp_cap < payload_len) {
                size_t alloc_sz = std::max<size_t>(payload_len, 12212224U);
                ctx->comp_buf = [dev newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
                ctx->comp_cap = ctx->comp_buf ? alloc_sz : 0;
            }
            if (!ctx->comp_buf) return false;
            // Ensure previous unpack reading comp_buf has finished before overwriting comp_buf
            for (int i = 0; i < 8; ++i) {
                if (ctx->bayer_slots[i].last_cmd) {
                    [ctx->bayer_slots[i].last_cmd waitUntilCompleted];
                    ctx->bayer_slots[i].last_cmd = nil;
                }
            }
            if (!sraw::pread_exact(fd, [ctx->comp_buf contents], payload_len, payload_file_off)) {
                return false;
            }
            if (!slot.buf || slot.cap < bayer_bytes) {
                slot.buf = [dev newBufferWithLength:bayer_bytes options:MTLResourceStorageModeShared];
                slot.cap = slot.buf ? bayer_bytes : 0;
            }
            if (!slot.buf) return false;

            SrawUnpackParams up{ width, height, rows_half, cols_tile, payload_len, raw_fmt };
            if (raw_fmt == 7U) {
                if (!sraw::validate_rdc7_header(static_cast<const uint8_t *>([ctx->comp_buf contents]), payload_len, width, height)) {
                    return false;
                }
                id<MTLComputeCommandEncoder> uenc = [cmd computeCommandEncoder];
                if (!uenc) return false;
                [uenc setComputePipelineState:ctx->pso_unpack_rdc7];
                [uenc setBuffer:ctx->comp_buf offset:0 atIndex:0];
                [uenc setBuffer:slot.buf offset:0 atIndex:1];
                [uenc setBytes:&up length:sizeof(up) atIndex:2];
                [uenc setBuffer:ctx->inv_compand_buf offset:0 atIndex:3];
                [uenc setBuffer:ctx->imin_gather_buf offset:0 atIndex:4];
                [uenc dispatchThreadgroups:MTLSizeMake(rows_half, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [uenc endEncoding];
            } else if (raw_fmt == 6U) {
                if ((width % 64U) != 0U || payload_len < static_cast<size_t>(width) * height) return false;
                id<MTLComputeCommandEncoder> uenc = [cmd computeCommandEncoder];
                if (!uenc) return false;
                [uenc setComputePipelineState:ctx->pso_unpack_rdc6];
                [uenc setBuffer:ctx->comp_buf offset:0 atIndex:0];
                [uenc setBuffer:slot.buf offset:0 atIndex:1];
                [uenc setBytes:&up length:sizeof(up) atIndex:2];
                [uenc setBuffer:ctx->inv_compand_buf offset:0 atIndex:3];
                [uenc setBuffer:ctx->imin_gather_buf offset:0 atIndex:4];
                [uenc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
                [uenc endEncoding];
            } else if (raw_fmt == 5U) {
                if ((width % 64U) != 0U || payload_len < static_cast<size_t>(rows_half) * cols_tile * 64U) return false;
                id<MTLComputeCommandEncoder> uenc = [cmd computeCommandEncoder];
                if (!uenc) return false;
                [uenc setComputePipelineState:ctx->pso_unpack_rdc5];
                [uenc setBuffer:ctx->comp_buf offset:0 atIndex:0];
                [uenc setBuffer:slot.buf offset:0 atIndex:1];
                [uenc setBytes:&up length:sizeof(up) atIndex:2];
                [uenc setBuffer:ctx->inv_compand_buf offset:0 atIndex:3];
                [uenc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
                [uenc endEncoding];
            } else if (raw_fmt == 4U) {
                if ((width % 64U) != 0U || payload_len < static_cast<size_t>(rows_half) * cols_tile * 60U) return false;
                size_t sum_bytes = static_cast<size_t>(rows_half) * cols_tile * 2U * 16U;
                if (!ctx->rdc4_sum_buf || ctx->rdc4_sum_cap < sum_bytes) {
                    size_t alloc_sz = std::max<size_t>(sum_bytes, 1424U * 67U * 2U * 16U);
                    ctx->rdc4_sum_buf = [dev newBufferWithLength:alloc_sz options:MTLResourceStorageModePrivate];
                    ctx->rdc4_sum_cap = ctx->rdc4_sum_buf ? alloc_sz : 0;
                }
                if (!ctx->rdc4_sum_buf) return false;
                id<MTLComputeCommandEncoder> uenc = [cmd computeCommandEncoder];
                if (!uenc) return false;
                [uenc setComputePipelineState:ctx->pso_unpack_rdc4_sum];
                [uenc setBuffer:ctx->comp_buf offset:0 atIndex:0];
                [uenc setBuffer:ctx->rdc4_sum_buf offset:0 atIndex:1];
                [uenc setBytes:&up length:sizeof(up) atIndex:2];
                [uenc setBuffer:ctx->imin_gather_buf offset:0 atIndex:3];
                [uenc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];

                [uenc setComputePipelineState:ctx->pso_unpack_rdc4_bilat];
                [uenc setBuffer:ctx->comp_buf offset:0 atIndex:0];
                [uenc setBuffer:ctx->rdc4_sum_buf offset:0 atIndex:1];
                [uenc setBuffer:slot.buf offset:0 atIndex:2];
                [uenc setBytes:&up length:sizeof(up) atIndex:3];
                [uenc setBuffer:ctx->inv_compand_buf offset:0 atIndex:4];
                [uenc setBuffer:ctx->imin_gather_buf offset:0 atIndex:5];
                [uenc dispatchThreads:MTLSizeMake(cols_tile, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
                [uenc endEncoding];
            } else if (raw_fmt >= 13U && raw_fmt <= 16U) {
                if (payload_len < static_cast<size_t>(width) * height * 2U) return false;
                id<MTLComputeCommandEncoder> uenc = [cmd computeCommandEncoder];
                if (!uenc) return false;
                [uenc setComputePipelineState:ctx->pso_unpack_raw16];
                [uenc setBuffer:ctx->comp_buf offset:0 atIndex:0];
                [uenc setBuffer:slot.buf offset:0 atIndex:1];
                [uenc setBytes:&up length:sizeof(up) atIndex:2];
                [uenc dispatchThreads:MTLSizeMake(width / 2U, rows_half, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
                [uenc endEncoding];
            } else {
                return false;
            }

            slot.key      = params.cache_key;
            slot.last_use = ++ctx->use_clock;
            slot.width    = width;
            slot.height   = height;
            src_bayer_buf = slot.buf;
        }

        id<MTLTexture> lut_tex = prepare_lut_texture_locked(*ctx, lut, gp);
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx->debayer_pso];
        [enc setBuffer:src_bayer_buf offset:0 atIndex:0];
        [enc setBuffer:dst_buf offset:0 atIndex:1];
        [enc setBytes:&gp length:sizeof(gp) atIndex:2];
        [enc setTexture:lut_tex atIndex:0];
        [enc setSamplerState:ctx->lut_sampler atIndex:0];

        MTLSize tg = MTLSizeMake(16, 16, 1);
        MTLSize ng = MTLSizeMake((params.dst_w + 15U) / 16U, (params.dst_h + 15U) / 16U, 1);
        [enc dispatchThreadgroups:ng threadsPerThreadgroup:tg];
        [enc endEncoding];

        ctx->bayer_slots[chosen_slot].last_cmd = cmd;
        [cmd commit];
        if (params.cache_key == 0ULL) {
            [cmd waitUntilCompleted];
        }
        return true;
    }
}

void render_bayer_to_ofx_cpu_window(
    const uint16_t *bayer,
    float *dst_base_rgba32f,
    int bounds_x1,
    int bounds_y1,
    int win_x1,
    int win_y1,
    int win_x2,
    int win_y2,
    const OfxRenderParams &params)
{
    if (!bayer || !dst_base_rgba32f || params.dst_w == 0 || params.dst_h == 0 ||
        params.act_w < 4 || params.act_h < 4) {
        return;
    }

    float rg, gg, bg, exp_gain, hl_rec, mtx[9];
    compute_resolve_color_matrix_and_gains(params, rg, gg, bg, exp_gain, hl_rec, mtx);
    FramingTransform ft = compute_framing(params.act_w, params.act_h, params.dst_w, params.dst_h, params.framing);
    auto lut = load_lut_cached(params.lut_path, params.lut_intensity);
    const float lut_mix = lut ? std::clamp(params.lut_intensity, 0.0f, 1.0f) : 0.0f;

    const float blk       = static_cast<float>(params.black_level);
    const float inv_range = 1.0f / std::max(1.0f, static_cast<float>(params.white_level) - blk);
    const int   act_w_i   = static_cast<int>(params.act_w);
    const int   act_h_i   = static_cast<int>(params.act_h);

    auto reflect_c = [](int c, int lim) -> int {
        if (c < 0) return -c;
        if (c >= lim) return 2 * lim - 2 - c;
        return c;
    };
    auto sample = [&](int x, int y) -> float {
        int cx = reflect_c(x, act_w_i);
        int cy = reflect_c(y, act_h_i);
        return (static_cast<float>(bayer[static_cast<size_t>(cy) * params.src_stride + cx]) - blk) * inv_range;
    };

    const uint8_t *base_bytes = reinterpret_cast<const uint8_t *>(dst_base_rgba32f);
    for (int y = win_y1; y < win_y2; ++y) {
        int dy = y - bounds_y1;
        if (dy < 0 || dy >= static_cast<int>(params.dst_h)) continue;

        float *row = reinterpret_cast<float *>(const_cast<uint8_t *>(base_bytes) + static_cast<int64_t>(dy) * params.dst_row_bytes);
        int top_y = params.flip_vertical ? dy : (static_cast<int>(params.dst_h) - 1 - dy);
        float fy  = ft.offset_y + (static_cast<float>(top_y) + 0.5f) * ft.scale - 0.5f;
        int   sy  = static_cast<int>(std::lrint(fy));

        for (int x = win_x1; x < win_x2; ++x) {
            int dx = x - bounds_x1;
            if (dx < 0 || dx >= static_cast<int>(params.dst_w)) continue;

            float *px = row + dx * 4;
            float fx = ft.offset_x + (static_cast<float>(dx) + 0.5f) * ft.scale - 0.5f;
            int   sx = static_cast<int>(std::lrint(fx));

            if (sx < 0 || sy < 0 || sx >= act_w_i || sy >= act_h_i) {
                px[0] = 0.0f; px[1] = 0.0f; px[2] = 0.0f; px[3] = 1.0f;
                continue;
            }

            float c  = sample(sx, sy);
            float n1 = sample(sx, sy - 1), s1 = sample(sx, sy + 1);
            float w1 = sample(sx - 1, sy), e1 = sample(sx + 1, sy);
            float n2 = sample(sx, sy - 2), s2 = sample(sx, sy + 2);
            float w2 = sample(sx - 2, sy), e2 = sample(sx + 2, sy);
            float nw = sample(sx - 1, sy - 1), ne = sample(sx + 1, sy - 1);
            float sw = sample(sx - 1, sy + 1), se = sample(sx + 1, sy + 1);

            float r_raw, g_raw, b_raw;
            int phase = ((sy & 1) << 1) | (sx & 1);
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
            float r_lin = r_raw * rg;
            float g_lin = g_raw * gg;
            float b_lin = b_raw * bg;

            float raw_lum = 0.25f * r_lin + 0.60f * g_lin + 0.15f * b_lin;
            if (raw_lum < 0.0040f) {
                float cw = std::clamp((raw_lum - 0.0004f) * (1.0f / 0.0036f), 0.0f, 1.0f);
                cw = cw * cw * (3.0f - 2.0f * cw);
                r_lin = raw_lum + (r_lin - raw_lum) * cw;
                g_lin = raw_lum + (g_lin - raw_lum) * cw;
                b_lin = raw_lum + (b_lin - raw_lum) * cw;
            }

            if (hl_rec > 0.0f) {
                float max_raw = std::max(r_raw, std::max(g_raw, b_raw));
                if (max_raw > 0.92f) {
                    float sat = std::clamp((max_raw - 0.92f) * (1.0f / 0.075f), 0.0f, 1.0f) * hl_rec;
                    float lum = 0.27f * r_lin + 0.63f * g_lin + 0.10f * b_lin;
                    float peak = std::max(lum, std::max(r_lin, std::max(g_lin, b_lin)));
                    float min_raw = std::min(r_raw, std::min(g_raw, b_raw));
                    float full_clip = std::clamp((min_raw - 0.90f) * (1.0f / 0.085f), 0.0f, 1.0f);
                    float target = lum + (peak - lum) * (1.0f - full_clip);
                    r_lin = r_lin + (target - r_lin) * sat;
                    g_lin = g_lin + (target - g_lin) * sat;
                    b_lin = b_lin + (target - b_lin) * sat;
                }
            }

            r_lin = std::max(0.0f, r_lin) * exp_gain;
            g_lin = std::max(0.0f, g_lin) * exp_gain;
            b_lin = std::max(0.0f, b_lin) * exp_gain;

            float r = mtx[0] * r_lin + mtx[1] * g_lin + mtx[2] * b_lin;
            float g = mtx[3] * r_lin + mtx[4] * g_lin + mtx[5] * b_lin;
            float b = mtx[6] * r_lin + mtx[7] * g_lin + mtx[8] * b_lin;

            r = apply_transfer_cpu(r, params.color_science, params.wb_premultiplied);
            g = apply_transfer_cpu(g, params.color_science, params.wb_premultiplied);
            b = apply_transfer_cpu(b, params.color_science, params.wb_premultiplied);

            if (lut && lut_mix > 0.0f) {
                lut->sample_trilinear(r, g, b, lut_mix, r, g, b);
            }

            px[0] = r;
            px[1] = g;
            px[2] = b;
            px[3] = 1.0f;
        }
    }
}

bool apply_filter_grade_metal(
    void *p_MetalCmdQ,
    const void *p_SrcMetalBuffer,
    void *p_DstMetalBuffer,
    const OfxRenderParams &params)
{
    if (!p_MetalCmdQ || !p_SrcMetalBuffer || !p_DstMetalBuffer || params.dst_w == 0 || params.dst_h == 0) {
        return false;
    }
    @autoreleasepool {
        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)p_MetalCmdQ;
        auto ctx = get_or_create_metal_ctx(queue.device);
        if (!ctx) return false;

        id<MTLBuffer> src_buf = (__bridge id<MTLBuffer>)const_cast<void *>(p_SrcMetalBuffer);
        id<MTLBuffer> dst_buf = (__bridge id<MTLBuffer>)p_DstMetalBuffer;
        if (!src_buf || !dst_buf) return false;

        float rg = 1.0f, gg = 1.0f, bg = 1.0f;
        if (!params.use_as_shot_wb) {
            float r0, g0, b0, r1, g1, b1;
            sraw::compute_wb_gains(5500U, r0, g0, b0);
            sraw::compute_wb_gains(static_cast<uint32_t>(std::clamp(params.wb_kelvin, 2000.0f, 12000.0f) + 0.5f), r1, g1, b1);
            float tint_g = std::exp2(-std::clamp(params.wb_tint, -100.0f, 100.0f) / 300.0f);
            rg = (r1 / std::max(0.01f, r0)) / tint_g;
            bg = (b1 / std::max(0.01f, b0)) / tint_g;
        }
        float exp_gain = std::exp2(std::clamp(params.exposure_ev, -6.0f, 6.0f));
        auto lut = load_lut_cached(params.lut_path, params.lut_intensity);

        GpuOfxParams gp{};
        gp.dst_w    = params.dst_w;
        gp.dst_h    = params.dst_h;
        gp.rg       = rg;
        gp.gg       = gg;
        gp.bg       = bg;
        gp.exp_gain = exp_gain;
        gp.lut_mix  = lut ? std::clamp(params.lut_intensity, 0.0f, 1.0f) : 0.0f;

        id<MTLTexture> lut_tex = nil;
        {
            std::lock_guard<std::mutex> lk(g_metal_mtx);
            lut_tex = prepare_lut_texture_locked(*ctx, lut, gp);
        }

        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        if (!cmd) return false;
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!enc) return false;
        [enc setComputePipelineState:ctx->filter_pso];
        [enc setBuffer:src_buf offset:0 atIndex:0];
        [enc setBuffer:dst_buf offset:0 atIndex:1];
        [enc setBytes:&gp length:sizeof(gp) atIndex:2];
        [enc setTexture:lut_tex atIndex:0];
        [enc setSamplerState:ctx->lut_sampler atIndex:0];

        MTLSize tg = MTLSizeMake(16, 16, 1);
        MTLSize ng = MTLSizeMake((params.dst_w + 15U) / 16U, (params.dst_h + 15U) / 16U, 1);
        [enc dispatchThreadgroups:ng threadsPerThreadgroup:tg];
        [enc endEncoding];
        [cmd commit];
        return true;
    }
}

void apply_filter_grade_cpu_window(
    const float *src_base_rgba32f,
    int32_t src_row_bytes,
    float *dst_base_rgba32f,
    int32_t dst_row_bytes,
    int bounds_x1,
    int bounds_y1,
    int win_x1,
    int win_y1,
    int win_x2,
    int win_y2,
    const OfxRenderParams &params)
{
    if (!dst_base_rgba32f) return;
    float rg = 1.0f, gg = 1.0f, bg = 1.0f;
    if (!params.use_as_shot_wb) {
        float r0, g0, b0, r1, g1, b1;
        sraw::compute_wb_gains(5500U, r0, g0, b0);
        sraw::compute_wb_gains(static_cast<uint32_t>(std::clamp(params.wb_kelvin, 2000.0f, 12000.0f) + 0.5f), r1, g1, b1);
        float tint_g = std::exp2(-std::clamp(params.wb_tint, -100.0f, 100.0f) / 300.0f);
        rg = (r1 / std::max(0.01f, r0)) / tint_g;
        bg = (b1 / std::max(0.01f, b0)) / tint_g;
    }
    float exp_gain = std::exp2(std::clamp(params.exposure_ev, -6.0f, 6.0f));
    auto lut = load_lut_cached(params.lut_path, params.lut_intensity);
    const float lut_mix = lut ? std::clamp(params.lut_intensity, 0.0f, 1.0f) : 0.0f;

    const uint8_t *src_bytes = reinterpret_cast<const uint8_t *>(src_base_rgba32f);
    uint8_t       *dst_bytes = reinterpret_cast<uint8_t *>(dst_base_rgba32f);

    for (int y = win_y1; y < win_y2; ++y) {
        int dy = y - bounds_y1;
        const float *srow = src_bytes ? reinterpret_cast<const float *>(src_bytes + static_cast<int64_t>(dy) * src_row_bytes) : nullptr;
        float       *drow = reinterpret_cast<float *>(dst_bytes + static_cast<int64_t>(dy) * dst_row_bytes);
        for (int x = win_x1; x < win_x2; ++x) {
            int dx = x - bounds_x1;
            float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
            if (srow) {
                r = srow[dx * 4 + 0] * rg * exp_gain;
                g = srow[dx * 4 + 1] * gg * exp_gain;
                b = srow[dx * 4 + 2] * bg * exp_gain;
                a = srow[dx * 4 + 3];
            }
            if (lut && lut_mix > 0.0f) {
                lut->sample_trilinear(r, g, b, lut_mix, r, g, b);
            }
            drow[dx * 4 + 0] = r;
            drow[dx * 4 + 1] = g;
            drow[dx * 4 + 2] = b;
            drow[dx * 4 + 3] = a;
        }
    }
}

} // namespace sraw_ofx
