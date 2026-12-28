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
#include <memory>
#include <mutex>
#include <string>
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
)MSL";

struct MetalLutCacheEntry {
    std::string    path;
    time_t         mtime = 0;
    uint32_t       size  = 0;
    id<MTLTexture> tex   = nil;
};

struct MetalContext {
    id<MTLDevice>               device        = nil;
    id<MTLCommandQueue>         queue         = nil;
    id<MTLComputePipelineState> pso_f32       = nil;
    id<MTLComputePipelineState> pso_u8        = nil;
    id<MTLSamplerState>         lut_sampler   = nil;
    id<MTLTexture>              dummy_lut_tex = nil;
    bool                        ok            = false;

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

            id<MTLFunction> fn_f32 = [lib newFunctionWithName:@"sraw_debayer_f32"];
            id<MTLFunction> fn_u8  = [lib newFunctionWithName:@"sraw_debayer_u8"];
            if (!fn_f32 || !fn_u8) return;

            pso_f32 = [device newComputePipelineStateWithFunction:fn_f32 error:&err];
            pso_u8  = [device newComputePipelineStateWithFunction:fn_u8 error:&err];
            if (!pso_f32 || !pso_u8) return;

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
    id<MTLBuffer> src_buf = nil;
    size_t        src_cap = 0;
    id<MTLBuffer> dst_buf = nil;
    size_t        dst_cap = 0;
};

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
    sraw::init_default_raw_settings(*s, self.asShotKelvin);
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
        ColorOutputMode eff_cmode = default_color_mode;
        float rg = 1.0f, gg = 1.0f, bg = 1.0f, exp_gain = 1.0f, hl_rec = 1.0f, contrast = 0.0f, saturation = 0.0f, mtx[9];
        resolve_raw_color_params(wb_kelvin, wb_premultiplied, default_color_mode, force_linear_709, settings,
                                 eff_cmode, rg, gg, bg, exp_gain, hl_rec, mtx, clip_iso, &contrast, &saturation);

        std::shared_ptr<const CubeLut3D> lut3d = get_cached_cube_lut(settings);
        id<MTLTexture> lut_tex = ctx.dummy_lut_tex;
        bool lut_active = false;
        if (lut3d && lut3d->valid) {
            id<MTLTexture> real_tex = get_or_create_metal_lut_texture(ctx, *lut3d);
            if (real_tex != nil) {
                lut_tex = real_tex;
                lut_active = true;
            }
        }

        size_t px_bytes = is_float32 ? 16U : 4U;
        size_t src_bytes = static_cast<size_t>(src_stride) * act_h * sizeof(uint16_t);
        size_t packed_row_bytes = static_cast<size_t>(dst_w) * px_bytes;
        size_t dst_bytes = packed_row_bytes * dst_h;

        static thread_local ThreadGpuBuffers tls;
        if (tls.src_cap < src_bytes || !tls.src_buf) {
            size_t alloc_sz = std::max<size_t>(src_bytes, 4288U * 2848U * sizeof(uint16_t));
            tls.src_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.src_buf) { tls.src_cap = 0; return false; }
            tls.src_cap = alloc_sz;
        }
        if (tls.dst_cap < dst_bytes || !tls.dst_buf) {
            size_t alloc_sz = std::max<size_t>(dst_bytes, 4240U * 2832U * 16U);
            tls.dst_buf = [ctx.device newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared];
            if (!tls.dst_buf) { tls.dst_cap = 0; return false; }
            tls.dst_cap = alloc_sz;
        }

        std::memcpy([tls.src_buf contents], bayer, src_bytes);

        SrawGpuParams p{};
        p.src_stride    = src_stride;
        p.act_w         = act_w;
        p.act_h         = act_h;
        p.dst_w         = dst_w;
        p.dst_h         = dst_h;
        p.dst_stride_px = dst_w;
        p.color_mode    = static_cast<uint32_t>(eff_cmode);
        bool full_res = (dst_w == act_w && dst_h == act_h);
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

        id<MTLCommandBuffer> cmd = [ctx.queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        if (!cmd || !enc) return false;

        id<MTLComputePipelineState> pso = is_float32 ? ctx.pso_f32 : ctx.pso_u8;
        [enc setComputePipelineState:pso];
        [enc setBuffer:tls.src_buf offset:0 atIndex:0];
        [enc setBuffer:tls.dst_buf offset:0 atIndex:1];
        [enc setBytes:&p length:sizeof(p) atIndex:2];
        [enc setTexture:lut_tex atIndex:0];
        [enc setSamplerState:ctx.lut_sampler atIndex:0];

        MTLSize tg = MTLSizeMake(16, 16, 1);
        MTLSize grid = MTLSizeMake(dst_w, dst_h, 1);
        [enc dispatchThreads:grid threadsPerThreadgroup:tg];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if ([cmd status] != MTLCommandBufferStatusCompleted) return false;

        const uint8_t *gpu_out = static_cast<const uint8_t *>([tls.dst_buf contents]);
        if (dst_row_bytes == static_cast<int32_t>(packed_row_bytes)) {
            std::memcpy(dst_base, gpu_out, dst_bytes);
        } else {
            for (uint32_t r = 0; r < dst_h; ++r) {
                std::memcpy(dst_base + static_cast<int64_t>(r) * dst_row_bytes,
                            gpu_out + static_cast<size_t>(r) * packed_row_bytes,
                            packed_row_bytes);
            }
        }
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
            target->clipFilePath = (clip_file_path && clip_file_path[0]) ? clip_file_path : "";
            target->clipInfo     = clip;
            target->autoColorMode = auto_detected_mode;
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
                                 : (clip.raw_fmt == 6U) ? "12-bit RDC6 SRAW-HQ" : "16-bit RAW16";
            NSString *cname = [NSString stringWithUTF8String:(clip_display_name && clip_display_name[0]) ? clip_display_name : "Sony SRAW Clip"];
            NSString *shutterStr = (clip.shutter_angle_mdeg >= 1000U)
                ? [NSString stringWithFormat:@"%.1f°", clip.shutter_angle_mdeg / 1000.0]
                : [NSString stringWithFormat:@"%u/%us", clip.shutter_num ? clip.shutter_num : 1U, clip.shutter_den ? clip.shutter_den : 50U];
            NSString *sub = [NSString stringWithFormat:@"%@  •  %ux%u (%s)  •  %.3f fps  •  ISO %u  •  %@  •  As Shot %u K%s",
                             cname, clip.active_w, clip.active_h, fmt_name,
                             static_cast<double>(clip.fps_num) / std::max(1U, clip.fps_den),
                             clip.iso ? clip.iso : 800U,
                             shutterStr,
                             target.asShotKelvin,
                             ((clip.color_hint & 4U) != 0U) ? "  •  S-Log3" : ""];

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
