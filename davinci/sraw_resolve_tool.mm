/*
 * sraw_resolve_tool.mm — Standalone CLI & OpenFX 1.4 Metal GPU Host Verifier for DaVinci Resolve
 *
 * Zero Adobe Premiere SDK dependency — compiles with only Xcode Command Line Tools + DaVinci Resolve's
 * built-in OpenFX-1.4 headers.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "ofxCore.h"
#include "ofxImageEffect.h"
#include "ofxGPURender.h"
#include "ofxMultiThread.h"

#include "sraw_ofx_metal.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

static bool write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t w = ::write(fd, p + done, len - done);
        if (w <= 0) return false;
        done += static_cast<size_t>(w);
    }
    return true;
}

static bool generate_test_sraw(
    const std::string &sraw_path,
    uint32_t num_frames,
    uint32_t width,
    uint32_t height,
    uint32_t raw_fmt,
    bool embed_gyro)
{
    int fd = ::open(sraw_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;

    uint32_t active_w = width;
    uint32_t active_h = height;
    uint32_t mode_key = 0x0820U;
    if (width == 4288U && height == 2848U) {
        active_w = 4240U;
        active_h = 2832U;
        mode_key = 0x0821U;
    } else if (width == 4288U && height == 2408U) {
        active_w = 4240U;
        active_h = 2392U;
    }

    const uint32_t fps_num = 24000U, fps_den = 1001U, sr = 48000U;
    const uint32_t wav_samples = static_cast<uint32_t>((static_cast<uint64_t>(num_frames) * sr * fps_den + fps_num / 2) / fps_num);
    const uint64_t out_frame_bytes = (raw_fmt == 4U)
        ? (static_cast<uint64_t>(width / 64U) * (height / 2U) * 60ULL)
        : (raw_fmt == 5U)
            ? (static_cast<uint64_t>(width / 64U) * (height / 2U) * 64ULL)
            : (raw_fmt == 7U)
                ? (static_cast<uint64_t>(width / 64U) * (height / 2U) * 30ULL)
                : (static_cast<uint64_t>(width) * height);

    std::vector<uint8_t> hdr(4096, 0);
    std::memcpy(hdr.data() + 0, "A7S3SRAW", 8);
    sraw::wr_u32(hdr.data() + 8,  3U);
    sraw::wr_u32(hdr.data() + 12, mode_key);
    sraw::wr_u32(hdr.data() + 16, width);
    sraw::wr_u32(hdr.data() + 20, height);
    sraw::wr_u32(hdr.data() + 24, active_w);
    sraw::wr_u32(hdr.data() + 28, active_h);
    sraw::wr_u64(hdr.data() + 32, out_frame_bytes);
    sraw::wr_u64(hdr.data() + 40, num_frames);
    sraw::wr_u32(hdr.data() + 48, raw_fmt); // 4 = RDC4 SRAW-LT, 6 = RDC6 SRAW-HQ
    sraw::wr_u32(hdr.data() + 52, fps_num);
    sraw::wr_u32(hdr.data() + 56, fps_den);
    sraw::wr_u32(hdr.data() + 60, 41708U);
    sraw::wr_u32(hdr.data() + 64, 4096U);
    sraw::wr_u32(hdr.data() + 68, 64U);
    sraw::wr_u32(hdr.data() + 72, 0U);
    sraw::wr_u32(hdr.data() + 76, 512U);
    sraw::wr_u32(hdr.data() + 80, 65535U);
    sraw::wr_u32(hdr.data() + 84, 12U);
    sraw::wr_u32(hdr.data() + 88, embed_gyro ? (2U | 4U) : 2U);
    sraw::wr_u32(hdr.data() + 100, 0x01020304U); // 01:02:03:04 BCD TC
    sraw::wr_u32(hdr.data() + 112, sr);
    sraw::wr_u16(hdr.data() + 116, 2U);
    sraw::wr_u16(hdr.data() + 118, 16U);
    sraw::wr_u32(hdr.data() + 124, 5500U);
    std::memcpy(hdr.data() + 128, "SONY", 5);
    std::memcpy(hdr.data() + 144, "ILCE-7SM3", 10);
    std::snprintf(reinterpret_cast<char *>(hdr.data() + 176), 32, "A001");
    std::snprintf(reinterpret_cast<char *>(hdr.data() + 240), 24, "2026-12-28 10:00:00");
    sraw::wr_u32(hdr.data() + 340, 800U);
    sraw::wr_u32(hdr.data() + 344, 1U);
    sraw::wr_u32(hdr.data() + 348, 48U);
    sraw::wr_u32(hdr.data() + 352, embed_gyro ? 3U : 0U);
    sraw::wr_u32(hdr.data() + 356, 180000U);
    if (embed_gyro) {
        uint8_t *ext = hdr.data() + 512U;
        std::memcpy(ext + 0U, "SRAWEXT1", 8U);
        sraw::wr_u32(ext + 8U,  1U);
        sraw::wr_u32(ext + 12U, 280U);  // f/2.8
        sraw::wr_u32(ext + 16U, 3500U); // 35.0 mm
        sraw::wr_u32(ext + 20U, 3500U);
        sraw::wr_u32(ext + 24U, 1200U); // 1.20 m
        sraw::wr_u32(ext + 28U, 800U);  // Base ISO 800
        sraw::wr_u32(ext + 32U, 800U);  // 800 EI
        ext[40U] = 1U;                  // Daylight WB
        ext[41U] = 1U;                  // Manual AE
        ext[42U] = 2U;                  // IBIS Active
        std::snprintf(reinterpret_cast<char *>(ext + 52U),  64U, "FE 35mm F1.4 GM");
        std::snprintf(reinterpret_cast<char *>(ext + 116U), 32U, "s-log3-cine");
        std::snprintf(reinterpret_cast<char *>(ext + 148U), 32U, "s-gamut3-cine");
    }

    if (!write_exact(fd, hdr.data(), hdr.size())) {
        ::close(fd);
        return false;
    }

    float rg, gg, bg;
    sraw::compute_wb_gains(5500U, rg, gg, bg);

    std::vector<uint16_t> bayer(static_cast<size_t>(width) * height, 512U);
    std::vector<uint8_t> rdc_payload(static_cast<size_t>(width) * height);
    std::vector<sraw::FrameEntry> entries;
    struct AudRec { uint64_t off; uint32_t bytes; };
    std::vector<AudRec> aud_entries;

    uint64_t cur_off = 4096ULL;
    uint32_t aud_cursor = 0U;

    for (uint32_t f = 0; f < num_frames; ++f) {
        uint32_t next_samp = static_cast<uint32_t>((static_cast<uint64_t>(f + 1U) * wav_samples) / std::max(1U, num_frames));
        uint32_t chunk_samp = (next_samp > aud_cursor) ? (next_samp - aud_cursor) : 0U;
        if (chunk_samp > 0U) {
            uint32_t pcm_bytes = chunk_samp * 4U;
            uint32_t pad_bytes = (16U - (pcm_bytes & 15U)) & 15U;
            std::vector<int16_t> pcm(static_cast<size_t>(chunk_samp) * 2U);
            for (uint32_t s = 0; s < chunk_samp; ++s) {
                double t = static_cast<double>(aud_cursor + s) / static_cast<double>(sr);
                pcm[s * 2 + 0] = static_cast<int16_t>(std::sin(2.0 * M_PI * 440.0 * t) * 14000.0);
                pcm[s * 2 + 1] = static_cast<int16_t>(std::sin(2.0 * M_PI * 880.0 * t) * 11000.0);
            }
            uint8_t ahdr[64] = {0};
            sraw::wr_u32(ahdr + 0, sraw::kChunkMagicAUD3);
            sraw::wr_u32(ahdr + 4, static_cast<uint32_t>(aud_entries.size()));
            sraw::wr_u32(ahdr + 8, pcm_bytes);
            sraw::wr_u16(ahdr + 12, static_cast<uint16_t>(pad_bytes));
            sraw::wr_u64(ahdr + 24, aud_cursor);
            uint8_t zpad[16] = {0};
            if (!write_exact(fd, ahdr, sizeof(ahdr)) ||
                !write_exact(fd, pcm.data(), pcm_bytes) ||
                (pad_bytes > 0U && !write_exact(fd, zpad, pad_bytes))) {
                ::close(fd);
                return false;
            }
            aud_entries.push_back({cur_off + 64ULL, pcm_bytes});
            cur_off += 64ULL + pcm_bytes + pad_bytes;
            aud_cursor = next_samp;
        }

        for (uint32_t y = 0; y < active_h; ++y) {
            float fy = static_cast<float>(y) / static_cast<float>(active_h);
            for (uint32_t x = 0; x < active_w; ++x) {
                float fx = static_cast<float>(x) / static_cast<float>(active_w);
                float r_s = 0.18f, g_s = 0.18f, b_s = 0.18f;
                if (fy < 0.55f) {
                    switch (static_cast<int>(fx * 6.0f)) {
                        case 0: r_s = 0.75f; g_s = 0.75f; b_s = 0.75f; break;
                        case 1: r_s = 0.75f; g_s = 0.65f; b_s = 0.08f; break;
                        case 2: r_s = 0.08f; g_s = 0.68f; b_s = 0.72f; break;
                        case 3: r_s = 0.10f; g_s = 0.65f; b_s = 0.12f; break;
                        case 4: r_s = 0.72f; g_s = 0.12f; b_s = 0.68f; break;
                        default:r_s = 0.78f; g_s = 0.10f; b_s = 0.10f; break;
                    }
                } else {
                    r_s = g_s = b_s = std::pow(fx, 2.2f) * 1.10f;
                }
                int phase = ((y & 1U) << 1) | (x & 1U);
                float rn = (phase == 0) ? (r_s / rg) : (phase == 3) ? (b_s / bg) : (g_s / gg);
                int32_t dn = 512 + static_cast<int32_t>(std::lround(rn * (65535.0f - 512.0f)));
                bayer[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(std::clamp(dn, 512, 65535));
            }
        }

        sraw::encode_rdc6_frame(bayer.data(), width, height, rdc_payload.data());
        const uint8_t *pay_ptr = rdc_payload.data();
        size_t pay_sz = rdc_payload.size();
        std::vector<uint8_t> lt_payload;
        if (raw_fmt == 4U) {
            lt_payload.resize(static_cast<size_t>(out_frame_bytes));
            sraw::transcode_rdc6_to_rdc4_lt(rdc_payload.data(), width, height, lt_payload.data());
            pay_ptr = lt_payload.data();
            pay_sz = lt_payload.size();
        } else if (raw_fmt == 5U) {
            lt_payload.resize(static_cast<size_t>(out_frame_bytes));
            sraw::transcode_rdc6_to_rdc5_lt(rdc_payload.data(), width, height, lt_payload.data());
            pay_ptr = lt_payload.data();
            pay_sz = lt_payload.size();
        } else if (raw_fmt == 7U) {
            sraw::transcode_rdc6_to_rdc7_lt(rdc_payload.data(), width, height, lt_payload);
            pay_ptr = lt_payload.data();
            pay_sz = lt_payload.size();
        }

        uint64_t f_ts_ns = 1000000000ULL + (static_cast<uint64_t>(f) * 1000000000ULL * fps_den) / fps_num;
        std::vector<sraw::ImuSample> gyro_pkt;
        if (embed_gyro) {
            gyro_pkt.resize(8U);
            uint64_t f_period_ns = (1000000000ULL * fps_den) / fps_num;
            for (uint32_t gi = 0; gi < 8U; ++gi) {
                uint64_t ts = f_ts_ns + (f_period_ns * gi) / 8ULL;
                double t_s = static_cast<double>(ts - 1000000000ULL) * 1e-9;
                gyro_pkt[gi].timestamp_ns = ts;
                gyro_pkt[gi].gx = static_cast<float>(0.15 * std::sin(2.0 * M_PI * 1.5 * t_s));
                gyro_pkt[gi].gy = static_cast<float>(0.22 * std::cos(2.0 * M_PI * 1.2 * t_s));
                gyro_pkt[gi].gz = static_cast<float>(0.05 * std::sin(2.0 * M_PI * 0.8 * t_s));
                gyro_pkt[gi].ax = 0.02f;
                gyro_pkt[gi].ay = -9.80665f;
                gyro_pkt[gi].az = 0.04f;
            }
        }
        uint16_t g_bytes = static_cast<uint16_t>(gyro_pkt.size() * sizeof(sraw::ImuSample));

        uint8_t fhdr[64] = {0};
        sraw::wr_u32(fhdr + 0, sraw::kFrameMagicFRM3);
        sraw::wr_u32(fhdr + 4, f);
        sraw::wr_u32(fhdr + 8, static_cast<uint32_t>(pay_sz));
        sraw::wr_u16(fhdr + 12, g_bytes);
        fhdr[14] = static_cast<uint8_t>(gyro_pkt.size());
        fhdr[15] = 1;
        sraw::wr_u64(fhdr + 16, f_ts_ns);
        sraw::wr_u32(fhdr + 32, 800U);
        sraw::wr_u32(fhdr + 36, 1U);
        sraw::wr_u32(fhdr + 40, 48U);
        sraw::wr_u32(fhdr + 44, 180000U);
        sraw::wr_u16(fhdr + 50, 5500U);

        if (!write_exact(fd, fhdr, sizeof(fhdr)) ||
            !write_exact(fd, pay_ptr, pay_sz) ||
            (g_bytes > 0U && !write_exact(fd, gyro_pkt.data(), g_bytes))) {
            ::close(fd);
            return false;
        }

        sraw::FrameEntry fe{};
        fe.file_offset = cur_off;
        fe.payload_len = static_cast<uint32_t>(pay_sz);
        fe.gyro_bytes  = g_bytes;
        fe.gyro_slots  = static_cast<uint8_t>(gyro_pkt.size());
        fe.flags       = 1;
        entries.push_back(fe);
        cur_off += 64ULL + pay_sz + g_bytes;
    }

    uint64_t audx_off = 0ULL;
    uint64_t aud_total_pcm = 0ULL;
    if (!aud_entries.empty()) {
        audx_off = cur_off;
        std::vector<uint8_t> audx(32 + aud_entries.size() * 16, 0);
        std::memcpy(audx.data(), "A7S3AUDX", 8);
        sraw::wr_u32(audx.data() + 8, 1U);
        sraw::wr_u32(audx.data() + 12, static_cast<uint32_t>(aud_entries.size()));
        for (size_t i = 0; i < aud_entries.size(); ++i) {
            sraw::wr_u64(audx.data() + 32 + i * 16 + 0, aud_entries[i].off);
            sraw::wr_u32(audx.data() + 32 + i * 16 + 8, aud_entries[i].bytes);
            aud_total_pcm += aud_entries[i].bytes;
        }
        sraw::wr_u64(audx.data() + 16, aud_total_pcm / 4ULL);
        if (!write_exact(fd, audx.data(), audx.size())) { ::close(fd); return false; }
        cur_off += audx.size();
    }

    uint64_t idx_off = cur_off;
    std::vector<uint8_t> idx(32 + entries.size() * 16, 0);
    std::memcpy(idx.data(), "A7M4INDX", 8);
    sraw::wr_u32(idx.data() + 8, static_cast<uint32_t>(entries.size()));
    sraw::wr_u32(idx.data() + 12, 16U);
    for (size_t i = 0; i < entries.size(); ++i) {
        uint8_t *e = idx.data() + 32 + i * 16;
        sraw::wr_u64(e + 0, entries[i].file_offset);
        sraw::wr_u32(e + 8, entries[i].payload_len);
        sraw::wr_u16(e + 12, entries[i].gyro_bytes);
        e[14] = entries[i].gyro_slots;
        e[15] = entries[i].flags;
    }
    if (!write_exact(fd, idx.data(), idx.size())) { ::close(fd); return false; }

    // Patch index_off & aud_index_off into file header
    uint8_t patch24[24] = {0};
    sraw::wr_u64(patch24 + 0, idx_off);
    sraw::wr_u64(patch24 + 8, audx_off);
    sraw::wr_u64(patch24 + 16, aud_total_pcm);
    bool ok = (::pwrite(fd, patch24, sizeof(patch24), 264) == static_cast<ssize_t>(sizeof(patch24)));
    ::close(fd);
    return ok;
}

// ---------- Minimal OpenFX 1.4 C++ Host Property Suite for Dynamic Binary Export Verification ----------

struct MockPropVal {
    std::vector<void *>      ptrs;
    std::vector<std::string> strs;
    std::vector<double>      dbls;
    std::vector<int>         ints;
};

struct MockPropSet {
    std::map<std::string, MockPropVal> props;
};

static OfxStatus propSetPointer(OfxPropertySetHandle p, const char *prop, int idx, void *val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto &v = ps->props[prop].ptrs;
    if (static_cast<int>(v.size()) <= idx) v.resize(idx + 1, nullptr);
    v[idx] = val;
    return kOfxStatOK;
}
static OfxStatus propSetString(OfxPropertySetHandle p, const char *prop, int idx, const char *val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto &v = ps->props[prop].strs;
    if (static_cast<int>(v.size()) <= idx) v.resize(idx + 1);
    v[idx] = val ? val : "";
    return kOfxStatOK;
}
static OfxStatus propSetDouble(OfxPropertySetHandle p, const char *prop, int idx, double val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto &v = ps->props[prop].dbls;
    if (static_cast<int>(v.size()) <= idx) v.resize(idx + 1, 0.0);
    v[idx] = val;
    return kOfxStatOK;
}
static OfxStatus propSetInt(OfxPropertySetHandle p, const char *prop, int idx, int val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto &v = ps->props[prop].ints;
    if (static_cast<int>(v.size()) <= idx) v.resize(idx + 1, 0);
    v[idx] = val;
    return kOfxStatOK;
}
static OfxStatus propSetPointerN(OfxPropertySetHandle p, const char *prop, int n, void *const *val) {
    for (int i = 0; i < n; ++i) propSetPointer(p, prop, i, val[i]);
    return kOfxStatOK;
}
static OfxStatus propSetStringN(OfxPropertySetHandle p, const char *prop, int n, const char *const *val) {
    for (int i = 0; i < n; ++i) propSetString(p, prop, i, val[i]);
    return kOfxStatOK;
}
static OfxStatus propSetDoubleN(OfxPropertySetHandle p, const char *prop, int n, const double *val) {
    for (int i = 0; i < n; ++i) propSetDouble(p, prop, i, val[i]);
    return kOfxStatOK;
}
static OfxStatus propSetIntN(OfxPropertySetHandle p, const char *prop, int n, const int *val) {
    for (int i = 0; i < n; ++i) propSetInt(p, prop, i, val[i]);
    return kOfxStatOK;
}
static OfxStatus propGetPointer(OfxPropertySetHandle p, const char *prop, int idx, void **val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto it = ps->props.find(prop);
    if (it == ps->props.end() || idx >= static_cast<int>(it->second.ptrs.size())) return kOfxStatErrBadIndex;
    *val = it->second.ptrs[idx];
    return kOfxStatOK;
}
static OfxStatus propGetString(OfxPropertySetHandle p, const char *prop, int idx, char **val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto it = ps->props.find(prop);
    if (it == ps->props.end() || idx >= static_cast<int>(it->second.strs.size())) return kOfxStatErrBadIndex;
    *val = const_cast<char *>(it->second.strs[idx].c_str());
    return kOfxStatOK;
}
static OfxStatus propGetDouble(OfxPropertySetHandle p, const char *prop, int idx, double *val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto it = ps->props.find(prop);
    if (it == ps->props.end() || idx >= static_cast<int>(it->second.dbls.size())) return kOfxStatErrBadIndex;
    *val = it->second.dbls[idx];
    return kOfxStatOK;
}
static OfxStatus propGetInt(OfxPropertySetHandle p, const char *prop, int idx, int *val) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto it = ps->props.find(prop);
    if (it == ps->props.end() || idx >= static_cast<int>(it->second.ints.size())) return kOfxStatErrBadIndex;
    *val = it->second.ints[idx];
    return kOfxStatOK;
}
static OfxStatus propGetPointerN(OfxPropertySetHandle p, const char *prop, int n, void **val) {
    for (int i = 0; i < n; ++i) { OfxStatus s = propGetPointer(p, prop, i, &val[i]); if (s != kOfxStatOK) return s; }
    return kOfxStatOK;
}
static OfxStatus propGetStringN(OfxPropertySetHandle p, const char *prop, int n, char **val) {
    for (int i = 0; i < n; ++i) { OfxStatus s = propGetString(p, prop, i, &val[i]); if (s != kOfxStatOK) return s; }
    return kOfxStatOK;
}
static OfxStatus propGetDoubleN(OfxPropertySetHandle p, const char *prop, int n, double *val) {
    for (int i = 0; i < n; ++i) { OfxStatus s = propGetDouble(p, prop, i, &val[i]); if (s != kOfxStatOK) return s; }
    return kOfxStatOK;
}
static OfxStatus propGetIntN(OfxPropertySetHandle p, const char *prop, int n, int *val) {
    for (int i = 0; i < n; ++i) { OfxStatus s = propGetInt(p, prop, i, &val[i]); if (s != kOfxStatOK) return s; }
    return kOfxStatOK;
}
static OfxStatus propReset(OfxPropertySetHandle p, const char *prop) {
    reinterpret_cast<MockPropSet *>(p)->props.erase(prop);
    return kOfxStatOK;
}
static OfxStatus propGetDimension(OfxPropertySetHandle p, const char *prop, int *dim) {
    auto *ps = reinterpret_cast<MockPropSet *>(p);
    auto it = ps->props.find(prop);
    if (it == ps->props.end()) { *dim = 0; return kOfxStatOK; }
    *dim = static_cast<int>(std::max({it->second.ptrs.size(), it->second.strs.size(), it->second.dbls.size(), it->second.ints.size()}));
    return kOfxStatOK;
}

static OfxPropertySuiteV1 g_prop_suite = {
    propSetPointer, propSetString, propSetDouble, propSetInt,
    propSetPointerN, propSetStringN, propSetDoubleN, propSetIntN,
    propGetPointer, propGetString, propGetDouble, propGetInt,
    propGetPointerN, propGetStringN, propGetDoubleN, propGetIntN,
    propReset, propGetDimension
};

static int print_json_info(const std::string &path) {
    sraw_ofx::OpenedSrawClip oc;
    if (!oc.open(path)) {
        std::fprintf(stderr, "ERROR: Failed to open .SRAW clip: %s\n", path.c_str());
        return 1;
    }
    const sraw::ClipInfo &ci = oc.info;
    const char *fmt = (ci.raw_fmt == 4U) ? "RDC4-LT"
                    : (ci.raw_fmt == 5U) ? "RDC5-LTv2"
                    : (ci.raw_fmt == 6U) ? "RDC6-HQ"
                    : (ci.raw_fmt == 7U) ? "RDC7-LTv3" : "RAW16";
    double fps = (ci.fps_den > 0) ? (static_cast<double>(ci.fps_num) / static_cast<double>(ci.fps_den)) : 24.0;
    uint64_t gyro_samples = 0;
    for (const auto &fe : ci.frames) gyro_samples += fe.gyro_bytes / sizeof(sraw::ImuSample);

    char tc[18];
    sraw::format_smpte_timecode(ci.tc_packed, ci.fps_num, ci.fps_den, tc);

    auto esc = [](const std::string &s) -> std::string {
        std::string out;
        for (char c : s) {
            if (c == '\\' || c == '"') out.push_back('\\');
            if (c >= 32) out.push_back(c);
        }
        return out;
    };

    std::string gamma_lbl = ci.friendly_gamma_label();
    std::string prim_lbl  = ci.friendly_primaries_label();
    std::printf(
        "{\"valid\":true,\"path\":\"%s\",\"width\":%u,\"height\":%u,\"active_w\":%u,\"active_h\":%u,"
        "\"format\":\"%s\",\"fps_num\":%u,\"fps_den\":%u,\"fps\":%.3f,\"frames\":%zu,"
        "\"timecode\":\"%s\",\"reel\":\"%s\",\"iso\":%u,\"base_iso\":%u,\"exposure_index\":%u,"
        "\"cine_ei_ev\":%.3f,\"log_mode\":%u,\"shutter_num\":%u,\"shutter_den\":%u,"
        "\"shutter_angle_mdeg\":%u,\"wb_kelvin\":%u,\"wb_tint\":%d,\"wb_mode\":\"%s\","
        "\"gamma_equation\":\"%s\",\"gamma_label\":\"%s\",\"color_primaries\":\"%s\",\"primaries_label\":\"%s\","
        "\"lens_model\":\"%s\",\"f_number\":%.2f,\"focal_length_mm\":%.2f,\"focal_length_35mm\":%.2f,"
        "\"focus_distance_m\":%.3f,\"ibis_mode\":\"%s\",\"has_ext_meta\":%s,\"from_companion_rtmd\":%s,"
        "\"slog3\":%s,\"has_audio\":%s,\"gyro_samples\":%llu}\n",
        esc(path).c_str(), ci.width, ci.height, ci.active_w, ci.active_h,
        fmt, ci.fps_num, ci.fps_den, fps, ci.frames.size(),
        tc, esc(ci.reel_name).c_str(), ci.iso, ci.effective_base_iso(), ci.effective_exposure_index(),
        ci.cine_ei_ev_offset(), ci.log_mode, ci.shutter_num, ci.shutter_den,
        ci.shutter_angle_mdeg, ci.wb_kelvin, static_cast<int>(ci.wb_tint_gm), esc(ci.wb_mode_label()).c_str(),
        esc(ci.gamma_equation).c_str(), esc(gamma_lbl).c_str(),
        esc(ci.color_primaries).c_str(), esc(prim_lbl).c_str(),
        esc(ci.lens_model).c_str(),
        ci.f_number_x100 / 100.0,
        ci.focal_length_x100 / 100.0,
        ci.focal_length_35mm_x100 / 100.0,
        ci.focus_distance_mm / 1000.0,
        esc(ci.ibis_mode_label()).c_str(),
        ci.has_ext_meta ? "true" : "false",
        ci.from_companion_rtmd ? "true" : "false",
        ci.is_slog3_clip() ? "true" : "false",
        ci.has_any_audio() ? "true" : "false",
        static_cast<unsigned long long>(gyro_samples));
    return 0;
}

static int export_fcpxml_bundle(const std::string &sraw_path, const std::string &out_dir) {
    sraw_ofx::OpenedSrawClip oc;
    if (!oc.open(sraw_path)) {
        std::fprintf(stderr, "ERROR: Invalid .SRAW clip: %s\n", sraw_path.c_str());
        return 1;
    }
    const sraw::ClipInfo &ci = oc.info;
    ::mkdir(out_dir.c_str(), 0755);

    std::string base = sraw_path;
    size_t sl = base.find_last_of('/');
    if (sl != std::string::npos) base = base.substr(sl + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);

    std::string wav_out = out_dir + "/" + base + "_Audio.wav";
    bool wrote_wav = ci.has_any_audio() && sraw::extract_clip_bwf_wav(oc.fd, ci, wav_out);

    uint32_t fn = (ci.fps_num > 0) ? ci.fps_num : 24000U;
    uint32_t fd = (ci.fps_den > 0) ? ci.fps_den : 1001U;
    uint64_t nframes = ci.frames.size();
    uint32_t fps_int = std::max(1U, static_cast<uint32_t>(std::lround(static_cast<double>(fn) / static_cast<double>(fd))));

    auto bcd2 = [](uint32_t b) -> uint32_t { return ((b >> 4) & 0xFU) * 10U + (b & 0xFU); };
    uint32_t hh = bcd2((ci.tc_packed >> 24) & 0x3FU);
    uint32_t mm = bcd2((ci.tc_packed >> 16) & 0x7FU);
    uint32_t ss = bcd2((ci.tc_packed >> 8) & 0x7FU);
    uint32_t ff = bcd2(ci.tc_packed & 0x3FU);
    uint64_t tc_frames = ((static_cast<uint64_t>(hh) * 3600ULL + static_cast<uint64_t>(mm) * 60ULL + ss) * fps_int) + ff;

    auto xml_esc = [](const std::string &s) -> std::string {
        std::string r;
        for (char c : s) {
            if (c == '&') r += "&amp;";
            else if (c == '<') r += "&lt;";
            else if (c == '>') r += "&gt;";
            else if (c == '"') r += "&quot;";
            else r.push_back(c);
        }
        return r;
    };
    auto url_encode_path = [](const std::string &p) -> std::string {
        std::string r = "file://";
        for (unsigned char c : p) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
                r.push_back(static_cast<char>(c));
            } else {
                char h[8];
                std::snprintf(h, sizeof(h), "%%%02X", c);
                r += h;
            }
        }
        return r;
    };

    std::string xml_path = out_dir + "/" + base + "_Resolve.fcpxml";
    FILE *fp = std::fopen(xml_path.c_str(), "wb");
    if (!fp) return 1;

    std::fprintf(fp, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE fcpxml>\n<fcpxml version=\"1.9\">\n");
    std::fprintf(fp, "  <resources>\n");
    std::fprintf(fp, "    <format id=\"r1\" name=\"FFVideoFormatRateUndefined\" frameDuration=\"%u/%us\" width=\"%u\" height=\"%u\"/>\n",
                 fd, fn, ci.active_w, ci.active_h);
    if (wrote_wav) {
        std::fprintf(fp, "    <asset id=\"r2\" name=\"%s_Audio\" start=\"0s\" duration=\"%llu/%us\" hasAudio=\"1\" audioSources=\"1\" audioChannels=\"2\" audioRate=\"48000\">\n",
                     xml_esc(base).c_str(), static_cast<unsigned long long>(nframes * fd), fn);
        std::fprintf(fp, "      <media-rep kind=\"original-media\" src=\"%s\"/>\n", xml_esc(url_encode_path(wav_out)).c_str());
        std::fprintf(fp, "    </asset>\n");
    }
    std::fprintf(fp, "  </resources>\n");
    std::fprintf(fp, "  <library>\n    <event name=\"Sony 12-bit SRAW\">\n");
    std::fprintf(fp, "      <project name=\"%s_SRAW\">\n", xml_esc(base).c_str());
    std::fprintf(fp, "        <sequence format=\"r1\" tcStart=\"%llu/%us\" tcFormat=\"NDF\" duration=\"%llu/%us\">\n",
                 static_cast<unsigned long long>(tc_frames * fd), fn,
                 static_cast<unsigned long long>(nframes * fd), fn);
    std::fprintf(fp, "          <spine>\n");
    std::fprintf(fp, "            <gap name=\"%s.SRAW (Apply OpenFX: Sony 12-bit SRAW Reader)\" offset=\"%llu/%us\" start=\"0s\" duration=\"%llu/%us\">\n",
                 xml_esc(base).c_str(),
                 static_cast<unsigned long long>(tc_frames * fd), fn,
                 static_cast<unsigned long long>(nframes * fd), fn);
    if (wrote_wav) {
        std::fprintf(fp, "              <asset-clip name=\"%s_Audio\" lane=\"-1\" offset=\"0s\" ref=\"r2\" duration=\"%llu/%us\" audioRole=\"dialogue\"/>\n",
                     xml_esc(base).c_str(), static_cast<unsigned long long>(nframes * fd), fn);
    }
    std::fprintf(fp, "            </gap>\n");
    std::fprintf(fp, "          </spine>\n        </sequence>\n      </project>\n    </event>\n  </library>\n</fcpxml>\n");
    std::fclose(fp);

    std::printf("{\"fcpxml\":\"%s\",\"wav\":\"%s\",\"frames\":%llu}\n",
                xml_path.c_str(), wrote_wav ? wav_out.c_str() : "",
                static_cast<unsigned long long>(nframes));
    return 0;
}

static int run_self_test() {
    char tmp_dir[] = "/tmp/sraw_resolve_test_XXXXXX";
    if (!::mkdtemp(tmp_dir)) return 1;
    std::string dir(tmp_dir);
    std::string lt_clip   = dir + "/C0001_LT.SRAW";
    std::string lut_file  = dir + "/WarmGrade.cube";
    std::string gcsv_file = dir + "/C0001_LT.gcsv";
    std::string dng_dir   = dir + "/CDNG";
    std::string xml_dir   = dir + "/FCPXML";

    assert(generate_test_sraw(lt_clip, 6, 4288, 2848, 7U /* RDC7 LTv3 */, true /* gyro */));

    {
        FILE *lf = std::fopen(lut_file.c_str(), "wb");
        assert(lf != nullptr);
        std::fprintf(lf, "TITLE \"Test Resolve Grade\"\nLUT_3D_SIZE 17\nDOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 1.0 1.0 1.0\n");
        for (int b = 0; b < 17; ++b) {
            for (int g = 0; g < 17; ++g) {
                for (int r = 0; r < 17; ++r) {
                    float rf = std::min(1.0f, (r / 16.0f) * 1.05f);
                    float gf = (g / 16.0f) * 0.98f;
                    float bf = (b / 16.0f) * 0.92f;
                    std::fprintf(lf, "%.6f %.6f %.6f\n", rf, gf, bf);
                }
            }
        }
        std::fclose(lf);
    }

    sraw_ofx::OpenedSrawClip oc;
    assert(oc.open(lt_clip) && oc.info.frames.size() == 6);
    assert(oc.info.has_ext_meta && oc.info.f_number_x100 == 280U && oc.info.focal_length_x100 == 3500U &&
           std::strcmp(oc.info.lens_model, "FE 35mm F1.4 GM") == 0 && oc.info.is_slog3_clip());
    size_t gyro_cnt = 0;
    assert(sraw::export_clip_gyroflow_gcsv(oc.fd, oc.info, gcsv_file, &gyro_cnt) && gyro_cnt == 48);
    assert(oc.export_cinemadng_sequence(dng_dir));
    assert(export_fcpxml_bundle(lt_clip, xml_dir) == 0);

    std::vector<uint16_t> bayer;
    uint32_t wb_k = 5500;
    bool wb_pre = false;
    assert(oc.decode_frame_bayer(0, bayer, wb_k, wb_pre));

    // Verify Apple Metal GPU vs Multi-Core CPU parity across ALL 5 Resolve Color Sciences + 3D LUT + OpenFX Y-up RGBA32f
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        assert(dev != nil);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        assert(queue != nil);

        const uint32_t tw = 640, th = 428;
        const size_t buf_bytes = static_cast<size_t>(tw) * th * 4 * sizeof(float);
        id<MTLBuffer> gpu_buf = [dev newBufferWithLength:buf_bytes options:MTLResourceStorageModeShared];
        assert(gpu_buf != nil);
        std::vector<float> cpu_buf(static_cast<size_t>(tw) * th * 4, 0.0f);

        for (uint32_t cs = 0; cs <= 4; ++cs) {
            sraw_ofx::OfxRenderParams rp{};
            rp.src_stride       = oc.info.width;
            rp.act_w            = oc.info.active_w;
            rp.act_h            = oc.info.active_h;
            rp.black_level      = oc.info.black_level;
            rp.white_level      = oc.info.white_level;
            rp.clip_wb_kelvin   = wb_k;
            rp.wb_premultiplied = wb_pre;
            rp.color_science    = static_cast<sraw_ofx::ResolveColorScience>(cs);
            rp.framing          = sraw_ofx::FRAMING_FIT;
            rp.exposure_ev      = 0.35f;
            rp.use_as_shot_wb   = false;
            rp.wb_kelvin        = 5800.0f;
            rp.wb_tint          = 6.0f;
            rp.highlight_rec    = 0.85f;
            rp.lut_path         = (cs == 0 || cs == 1) ? lut_file.c_str() : nullptr;
            rp.lut_intensity    = 0.75f;
            rp.dst_w            = tw;
            rp.dst_h            = th;
            rp.dst_row_bytes    = static_cast<int32_t>(tw * 4 * sizeof(float));
            rp.cache_key        = 100ULL + cs;

            assert(sraw_ofx::render_compressed_to_ofx_metal(
                (__bridge void *)queue,
                oc.fd,
                oc.info.frames[0].file_offset + oc.info.frame_hdr_size,
                oc.info.frames[0].payload_len,
                oc.info.raw_fmt,
                oc.info.width,
                oc.info.height,
                (__bridge void *)gpu_buf,
                rp));
            id<MTLCommandBuffer> sync_cb = [queue commandBuffer];
            [sync_cb commit];
            [sync_cb waitUntilCompleted];

            sraw_ofx::render_bayer_to_ofx_cpu_window(
                bayer.data(), cpu_buf.data(), 0, 0, 0, 0, static_cast<int>(tw), static_cast<int>(th), rp);

            const float *gptr = static_cast<const float *>([gpu_buf contents]);
            float max_diff = 0.0f;
            for (size_t i = 0; i < cpu_buf.size(); ++i) {
                max_diff = std::max(max_diff, std::fabs(gptr[i] - cpu_buf[i]));
            }
            assert(max_diff < 3.5e-3f);

            // Verify OpenFX canonical Y-up & RGBA channel order on Red bar (top of frame => high OpenFX Y, right side => x ~ 92%)
            size_t red_bar_idx = (static_cast<size_t>(th * 3 / 4) * tw + (tw * 11 / 12)) * 4;
            assert(gptr[red_bar_idx + 0] > gptr[red_bar_idx + 1] && gptr[red_bar_idx + 0] > gptr[red_bar_idx + 2]);
            assert(std::fabs(gptr[red_bar_idx + 3] - 1.0f) < 1e-5f);
        }
    }

    std::printf("RESOLVE SRAW SELF-TEST PASSED (DWG/DI + S-Log3 + ACEScct + Rec.709 + Linear + 3D LUT Metal==CPU parity verified)\n");
    std::string rm_cmd = "rm -rf \"" + dir + "\"";
    (void)std::system(rm_cmd.c_str());
    return 0;
}

static int test_ofx_binary(const std::string &ofx_bin_path) {
    void *h = ::dlopen(ofx_bin_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        std::fprintf(stderr, "ERROR: dlopen(%s) failed: %s\n", ofx_bin_path.c_str(), ::dlerror());
        return 1;
    }
    using GetNumFn = int (*)();
    using GetPlugFn = OfxPlugin *(*)(int);
    auto get_num = reinterpret_cast<GetNumFn>(::dlsym(h, "OfxGetNumberOfPlugins"));
    auto get_plug = reinterpret_cast<GetPlugFn>(::dlsym(h, "OfxGetPlugin"));
    if (!get_num || !get_plug) {
        std::fprintf(stderr, "ERROR: Missing OfxGetNumberOfPlugins / OfxGetPlugin exports in %s\n", ofx_bin_path.c_str());
        ::dlclose(h);
        return 1;
    }

    int count = get_num();
    if (count < 1) {
        std::fprintf(stderr, "ERROR: OfxGetNumberOfPlugins returned %d\n", count);
        ::dlclose(h);
        return 1;
    }
    OfxPlugin *plug = get_plug(0);
    if (!plug || !plug->pluginIdentifier || std::strcmp(plug->pluginIdentifier, "org.a7s3plus.resolve.SRAWReader") != 0) {
        std::fprintf(stderr, "ERROR: Unexpected OpenFX pluginIdentifier in %s\n", ofx_bin_path.c_str());
        ::dlclose(h);
        return 1;
    }

    MockPropSet host_props;
    propSetString(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxPropName, 0, "uk.co.thefoundry.OfxImageEffectHost");
    propSetInt(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropSupportsOverlays, 0, 1);
    propSetInt(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropSupportsMultiResolution, 0, 1);
    propSetString(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropSupportedComponents, 0, kOfxImageComponentRGBA);
    propSetString(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropSupportedPixelDepths, 0, kOfxBitDepthFloat);
    propSetString(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropSupportedContexts, 0, kOfxImageEffectContextGenerator);
    propSetString(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropSupportedContexts, 1, kOfxImageEffectContextFilter);
    propSetString(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropSupportedContexts, 2, kOfxImageEffectContextGeneral);
    propSetString(reinterpret_cast<OfxPropertySetHandle>(&host_props), kOfxImageEffectPropMetalRenderSupported, 0, "true");

    OfxHost host{};
    host.host = reinterpret_cast<OfxPropertySetHandle>(&host_props);
    host.fetchSuite = [](OfxPropertySetHandle, const char *suiteName, int ver) -> const void * {
        if (std::strcmp(suiteName, kOfxPropertySuite) == 0 && ver == 1) return &g_prop_suite;
        return nullptr;
    };
    if (plug->setHost) plug->setHost(&host);

    std::printf("OPENFX BINARY EXPORT TEST PASSED: %s -> id=%s v%u.%u (%d plugin)\n",
                ofx_bin_path.c_str(), plug->pluginIdentifier, plug->pluginVersionMajor, plug->pluginVersionMinor, count);
    ::dlclose(h);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--self-test") == 0) {
        return run_self_test();
    }
    if (argc >= 3 && std::strcmp(argv[1], "--test-ofx") == 0) {
        return test_ofx_binary(argv[2]);
    }
    if (argc >= 3 && std::strcmp(argv[1], "--json-info") == 0) {
        return print_json_info(argv[2]);
    }
    if (argc >= 3 && std::strcmp(argv[1], "--info") == 0) {
        sraw_ofx::OpenedSrawClip oc;
        if (!oc.open(argv[2])) {
            std::fprintf(stderr, "ERROR: Failed to open %s\n", argv[2]);
            return 1;
        }
        const sraw::ClipInfo &ci = oc.info;
        const char *fmt = (ci.raw_fmt == 4U) ? "RDC4-LT"
                    : (ci.raw_fmt == 5U) ? "RDC5-LTv2"
                    : (ci.raw_fmt == 6U) ? "RDC6-HQ"
                    : (ci.raw_fmt == 7U) ? "RDC7-LTv3" : "RAW16";
        double fps = (ci.fps_den > 0) ? (static_cast<double>(ci.fps_num) / static_cast<double>(ci.fps_den)) : 24.0;
        char tc[18];
        sraw::format_smpte_timecode(ci.tc_packed, ci.fps_num, ci.fps_den, tc);
        std::string gamma_lbl = ci.friendly_gamma_label();
        std::string prim_lbl  = ci.friendly_primaries_label();
        char lens_buf[192] = "";
        if (ci.lens_model[0] != '\0' || ci.f_number_x100 > 0U || ci.focal_length_x100 > 0U) {
            std::snprintf(lens_buf, sizeof(lens_buf), " | Lens: %s %.1fmm f/%.2g (Focus %.2fm)",
                          ci.lens_model[0] ? ci.lens_model : "E-Mount",
                          ci.focal_length_x100 / 100.0,
                          ci.f_number_x100 / 100.0,
                          ci.focus_distance_mm / 1000.0);
        }
        std::printf("Magic: A7S3SRAW | Res: %ux%u (active %ux%u) | Format: %s (%s / %s) | Frames: %zu @ %.3f fps | TC: %s | ISO: %u (Base %u / %u EI) | Shutter: %u/%us | WB: %uK (%s)%s\n",
                    ci.width, ci.height, ci.active_w, ci.active_h, fmt,
                    gamma_lbl.c_str(), prim_lbl.c_str(), ci.frames.size(), fps,
                    tc, ci.iso, ci.effective_base_iso(), ci.effective_exposure_index(),
                    ci.shutter_num, ci.shutter_den, ci.wb_kelvin, ci.wb_mode_label(), lens_buf);
        return 0;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--extract-wav") == 0) {
        sraw_ofx::OpenedSrawClip oc;
        if (!oc.open(argv[2])) return 1;
        if (!sraw::extract_clip_bwf_wav(oc.fd, oc.info, argv[3])) {
            std::fprintf(stderr, "ERROR: No audio stream found or failed writing %s\n", argv[3]);
            return 1;
        }
        std::printf("Extracted synced 48 kHz BWF WAV -> %s\n", argv[3]);
        return 0;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--export-gcsv") == 0) {
        sraw_ofx::OpenedSrawClip oc;
        if (!oc.open(argv[2])) return 1;
        if (!sraw::export_clip_gyroflow_gcsv(oc.fd, oc.info, argv[3])) {
            std::fprintf(stderr, "ERROR: No IMU telemetry samples found in %s\n", argv[2]);
            return 1;
        }
        std::printf("Exported Gyroflow v1.3 .gcsv -> %s\n", argv[3]);
        return 0;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--export-dng") == 0) {
        sraw_ofx::OpenedSrawClip oc;
        if (!oc.open(argv[2])) return 1;
        if (!oc.export_cinemadng_sequence(argv[3])) {
            std::fprintf(stderr, "ERROR: CinemaDNG export failed for %s\n", argv[2]);
            return 1;
        }
        std::printf("Exported %zu lossless CinemaDNG 1.4 frames (%ux%u RGGB) + synced BWF .wav -> %s\n",
                    oc.info.frames.size(), oc.info.active_w, oc.info.active_h, argv[3]);
        return 0;
    }
    if (argc >= 4 && std::strcmp(argv[1], "--export-fcpxml") == 0) {
        return export_fcpxml_bundle(argv[2], argv[3]);
    }
    if (argc >= 3 && (std::strcmp(argv[1], "--make-test") == 0 || std::strcmp(argv[1], "--make-test-lt") == 0)) {
        uint32_t nf  = (argc >= 4) ? static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10)) : 24U;
        uint32_t w   = (argc >= 5) ? static_cast<uint32_t>(std::strtoul(argv[4], nullptr, 10)) : 4288U;
        uint32_t h   = (argc >= 6) ? static_cast<uint32_t>(std::strtoul(argv[5], nullptr, 10)) : 2848U;
        uint32_t fmt = (std::strcmp(argv[1], "--make-test-lt") == 0) ? 4U : 6U;
        if (!generate_test_sraw(argv[2], nf, w, h, fmt, true)) return 1;
        std::printf("Generated test .SRAW clip -> %s (%ux%u, %u frames)\n", argv[2], w, h, nf);
        return 0;
    }

    std::fprintf(stderr,
        "Usage:\n"
        "  sraw_resolve_tool --self-test\n"
        "  sraw_resolve_tool --info <clip.SRAW>\n"
        "  sraw_resolve_tool --json-info <clip.SRAW>\n"
        "  sraw_resolve_tool --extract-wav <clip.SRAW> <out.wav>\n"
        "  sraw_resolve_tool --export-gcsv <clip.SRAW> <out.gcsv>\n"
        "  sraw_resolve_tool --export-dng <clip.SRAW> <out_dir>\n"
        "  sraw_resolve_tool --export-fcpxml <clip.SRAW> <out_dir>\n");
    return 1;
}
