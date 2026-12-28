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
)MSL";

struct BayerGpuSlot {
    id<MTLBuffer>        buf      = nil;
    size_t               cap      = 0;
    uint64_t             key      = 0;
    id<MTLCommandBuffer> last_cmd = nil;
};

struct PerDeviceMetalContext {
    id<MTLDevice>               device        = nil;
    id<MTLComputePipelineState> debayer_pso   = nil;
    id<MTLComputePipelineState> filter_pso    = nil;
    id<MTLSamplerState>         lut_sampler   = nil;
    id<MTLTexture>              dummy_lut_tex = nil;
    id<MTLTexture>              lut_tex       = nil;
    std::string                 lut_path;
    time_t                      lut_mtime     = 0;
    uint32_t                    lut_size      = 0;

    BayerGpuSlot                bayer_slots[4];
    uint32_t                    next_slot     = 0;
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

    id<MTLFunction> fn_debayer = [lib newFunctionWithName:@"SrawResolveDebayerKernel"];
    id<MTLFunction> fn_filter  = [lib newFunctionWithName:@"SrawResolveFilterKernel"];
    if (!fn_debayer || !fn_filter) return nullptr;

    id<MTLComputePipelineState> pso_debayer = [dev newComputePipelineStateWithFunction:fn_debayer error:&err];
    id<MTLComputePipelineState> pso_filter  = [dev newComputePipelineStateWithFunction:fn_filter error:&err];
    if (!pso_debayer || !pso_filter) return nullptr;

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
    ctx->device        = dev;
    ctx->debayer_pso   = pso_debayer;
    ctx->filter_pso    = pso_filter;
    ctx->lut_sampler   = samp;
    ctx->dummy_lut_tex = dummy_tex;
    g_device_map[key]  = ctx;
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
    float tint     = p.use_as_shot_wb ? 0.0f : std::clamp(p.wb_tint, -100.0f, 100.0f);
    float tint_g   = std::exp2(-tint / 300.0f);

    float rg = 1.0f, gg = 1.0f, bg = 1.0f;
    if (p.wb_premultiplied) {
        sraw::compute_camlv_wb_gains(target_k, tint, rg, gg, bg);
    } else {
        sraw::compute_wb_gains(static_cast<uint32_t>(target_k + 0.5f), rg, gg, bg);
        rg /= tint_g;
        bg /= tint_g;
    }

    float base_iso = static_cast<float>((p.clip_iso >= 50U && p.clip_iso <= 409600U) ? p.clip_iso : 800U);
    float iso_gain = (p.target_iso >= 50U && p.target_iso <= 409600U) ? (static_cast<float>(p.target_iso) / base_iso) : 1.0f;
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
                for (int i = 0; i < 4; ++i) {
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
                src_bayer_buf = ctx->bayer_slots[chosen_slot].buf;
            } else {
                chosen_slot = ctx->next_slot & 3U;
                ctx->next_slot = (chosen_slot + 1U) & 3U;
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
                slot.key = params.cache_key;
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
