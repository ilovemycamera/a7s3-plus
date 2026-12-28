#pragma once
/*
 * sraw_ofx_metal.h — Color Science (DaVinci Wide Gamut / Intermediate, Sony S-Log3 / S-Gamut3.Cine,
 * ACEScct / AP1, Rec.709 Soft-Shoulder, Linear) + Apple Metal GPU & Multi-Core CPU Debayer Engine
 * for DaVinci Resolve OpenFX 1.4 (RGBA32Float, OpenFX canonical Y-up coordinates).
 */

#include <cstdint>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <vector>
#include "../premiere/sraw_codec.h"

namespace sraw_ofx {

// RAII file-descriptor + ClipInfo wrapper shared by SRAWStudio.ofx.bundle and sraw_resolve_tool
struct OpenedSrawClip {
    int            fd   = -1;
    std::string    path;
    sraw::ClipInfo info;

    OpenedSrawClip() = default;
    ~OpenedSrawClip() { close(); }
    OpenedSrawClip(const OpenedSrawClip &) = delete;
    OpenedSrawClip &operator=(const OpenedSrawClip &) = delete;

    void close() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        info = sraw::ClipInfo{};
    }

    bool open(const std::string &sraw_path) {
        close();
        int nfd = ::open(sraw_path.c_str(), O_RDONLY);
        if (nfd < 0) return false;
        sraw::ClipInfo ci;
        if (!sraw::parse_sraw_clip(nfd, sraw_path, ci) || !ci.valid || ci.frames.empty()) {
            ::close(nfd);
            return false;
        }
        fd   = nfd;
        path = sraw_path;
        info = std::move(ci);
        return true;
    }

    bool read_frame_meta(
        uint32_t frame_idx,
        uint32_t &out_wb_kelvin,
        bool &out_wb_premult,
        uint32_t *out_iso = nullptr,
        uint32_t *out_sh_num = nullptr,
        uint32_t *out_sh_den = nullptr,
        uint32_t *out_fnum_x100 = nullptr,
        uint32_t *out_flen_x100 = nullptr) const
    {
        if (fd < 0 || !info.valid || info.frames.empty()) return false;
        if (frame_idx >= info.frames.size()) {
            frame_idx = static_cast<uint32_t>(info.frames.size() - 1U);
        }
        const sraw::FrameEntry &fe = info.frames[frame_idx];
        out_wb_kelvin  = (info.wb_kelvin >= 1500U && info.wb_kelvin <= 20000U) ? info.wb_kelvin : 5500U;
        out_wb_premult = ((info.color_hint & 1U) != 0U);
        uint32_t f_iso  = info.iso;
        uint32_t f_shn  = info.shutter_num;
        uint32_t f_shd  = info.shutter_den;
        uint32_t f_fnum = info.f_number_x100;
        uint32_t f_flen = info.focal_length_x100;

        if (info.frame_hdr_size >= 56U) {
            uint8_t fhdr[64] = {0};
            if (sraw::pread_exact(fd, fhdr, std::min<uint32_t>(64U, info.frame_hdr_size), fe.file_offset) &&
                sraw::rd_u32(fhdr + 0) == sraw::kFrameMagicFRM3) {
                uint32_t h_iso   = sraw::rd_u32(fhdr + 32);
                uint32_t h_shn   = sraw::rd_u32(fhdr + 36);
                uint32_t h_shd   = sraw::rd_u32(fhdr + 40);
                uint16_t h_flags = sraw::rd_u16(fhdr + 48);
                uint16_t h_wb    = sraw::rd_u16(fhdr + 50);
                uint16_t h_fnum  = sraw::rd_u16(fhdr + 52);
                uint16_t h_fl10  = sraw::rd_u16(fhdr + 54);

                // In Cine EI (log_mode 2 or 3), keep hardware sensor Base ISO in f_iso and rated EI in info.exposure_index
                if (h_iso >= 40U && info.log_mode < 2U && !info.from_companion_rtmd) {
                    f_iso = h_iso;
                }
                // Only override shutter/WB from FRM3 when explicitly flagged (never let AWB 5500K / 1/(2*fps) placeholders clobber RTMD)
                if (h_shn > 0U && h_shd > 0U && ((h_flags & (1U << 5)) != 0U || !info.has_ext_meta)) {
                    f_shn = h_shn;
                    f_shd = h_shd;
                }
                if (h_wb >= 1500U && h_wb <= 20000U &&
                    ((h_flags & (1U << 4)) != 0U || (!info.has_ext_meta && (info.color_hint & 8U) != 0U))) {
                    out_wb_kelvin = h_wb;
                }
                if (h_fnum > 0U) f_fnum = h_fnum;
                if (h_fl10 > 0U) f_flen = static_cast<uint32_t>(h_fl10) * 10U;
            }
        }
        if (out_iso) *out_iso = f_iso;
        if (out_sh_num) *out_sh_num = f_shn;
        if (out_sh_den) *out_sh_den = f_shd;
        if (out_fnum_x100) *out_fnum_x100 = f_fnum;
        if (out_flen_x100) *out_flen_x100 = f_flen;
        return true;
    }

    bool decode_frame_bayer(
        uint32_t frame_idx,
        std::vector<uint16_t> &out_bayer,
        uint32_t &out_wb_kelvin,
        bool &out_wb_premult,
        uint32_t *out_iso = nullptr,
        uint32_t *out_sh_num = nullptr,
        uint32_t *out_sh_den = nullptr) const
    {
        if (!read_frame_meta(frame_idx, out_wb_kelvin, out_wb_premult, out_iso, out_sh_num, out_sh_den)) {
            return false;
        }
        if (frame_idx >= info.frames.size()) {
            frame_idx = static_cast<uint32_t>(info.frames.size() - 1U);
        }
        const sraw::FrameEntry &fe = info.frames[frame_idx];
        std::vector<uint8_t> payload(fe.payload_len);
        if (!sraw::pread_exact(fd, payload.data(), fe.payload_len, fe.file_offset + info.frame_hdr_size)) {
            return false;
        }
        out_bayer.resize(static_cast<size_t>(info.width) * info.height);
        return sraw::decode_bayer_u16(payload.data(), payload.size(), info.width, info.height, info.raw_fmt, out_bayer.data());
    }

    bool export_cinemadng_sequence(const std::string &out_dir) const {
        if (fd < 0 || !info.valid || info.frames.empty()) return false;
        ::mkdir(out_dir.c_str(), 0755);

        std::string stem = path;
        auto sl = stem.find_last_of("/\\");
        if (sl != std::string::npos) stem = stem.substr(sl + 1);
        auto dot = stem.find_last_of('.');
        if (dot != std::string::npos) stem = stem.substr(0, dot);

        std::vector<uint16_t> bayer;
        for (uint32_t f = 0; f < info.frames.size(); ++f) {
            uint32_t f_wb = info.wb_kelvin, f_iso = info.iso, f_shn = info.shutter_num, f_shd = info.shutter_den;
            bool wb_pre = false;
            if (!decode_frame_bayer(f, bayer, f_wb, wb_pre, &f_iso, &f_shn, &f_shd)) return false;

            sraw::ClipInfo frame_ci = info;
            frame_ci.wb_kelvin   = f_wb;
            frame_ci.iso         = f_iso;
            frame_ci.shutter_num = f_shn;
            frame_ci.shutter_den = f_shd;

            char dng_name[128];
            std::snprintf(dng_name, sizeof(dng_name), "%s_%06u.dng", stem.c_str(), f);
            if (!sraw::write_cinemadng_frame(bayer.data(), info.width, frame_ci, f, nullptr, out_dir + "/" + dng_name)) {
                return false;
            }
        }
        if (info.has_any_audio()) {
            (void)sraw::extract_clip_bwf_wav(fd, info, out_dir + "/" + stem + ".wav");
        }
        return true;
    }
};

enum ResolveColorScience : uint32_t {
    CS_DAVINCI_WG_INTERMEDIATE = 0, // DaVinci Wide Gamut / DaVinci Intermediate (native RCM working space)
    CS_SLOG3_SGAMUT3_CINE      = 1, // Sony S-Log3 / S-Gamut3.Cine
    CS_ACESCCT_AP1             = 2, // AMPAS ACEScct / AP1
    CS_REC709_SOFT             = 3, // Sony S-Cinetone Filmic Rec.709 (display-referred)
    CS_LINEAR_SGAMUT3_CINE     = 4, // Linear Scene-Referred S-Gamut3.Cine
};

enum FramingMode : uint32_t {
    FRAMING_FIT  = 0, // Aspect-preserving Fit (letterbox / pillarbox)
    FRAMING_FILL = 1, // Aspect-preserving Fill (center crop)
    FRAMING_1TO1 = 2, // 1:1 Native Sensor Pixels centered in timeline frame
};

struct OfxRenderParams {
    uint32_t src_stride        = 0;
    uint32_t act_w             = 0;
    uint32_t act_h             = 0;
    uint32_t black_level       = 512;
    uint32_t white_level       = 65535;
    uint32_t clip_wb_kelvin      = 5500;
    uint32_t clip_iso            = 800;
    uint32_t clip_exposure_index = 0; // 0 = same as clip_iso; non-zero applies Cine EI As-Shot exposure offset
    uint32_t target_iso          = 0; // 0 = As Shot ISO / EI
    float    clip_wb_tint        = 0.0f;
    bool     wb_premultiplied    = false;

    ResolveColorScience color_science = CS_DAVINCI_WG_INTERMEDIATE;
    FramingMode         framing       = FRAMING_FIT;
    float               exposure_ev   = 0.0f;
    bool                use_as_shot_wb = true;
    float               wb_kelvin     = 5500.0f;
    float               wb_tint       = 0.0f;
    float               highlight_rec = 0.85f; // 0.0 .. 1.0
    float               lut_intensity = 1.0f;  // 0.0 .. 1.0
    const char         *lut_path      = nullptr;

    uint32_t dst_w             = 0;
    uint32_t dst_h             = 0;
    int32_t  dst_row_bytes     = 0; // Byte stride for CPU rendering
    bool     flip_vertical     = false; // false = canonical OpenFX Y-up (row 0 = bottom of image)
    uint64_t cache_key         = 0; // Optional unique frame ID to avoid redundant Metal Bayer uploads
};

void compute_resolve_color_matrix_and_gains(
    const OfxRenderParams &p,
    float &out_rg,
    float &out_gg,
    float &out_bg,
    float &out_exp_gain,
    float &out_hl_rec,
    float out_matrix[9]);

bool render_bayer_to_ofx_metal(
    void *p_MetalCmdQ,
    const uint16_t *bayer,
    void *p_DstMetalBuffer,
    const OfxRenderParams &params);

bool render_compressed_to_ofx_metal(
    void *p_MetalCmdQ,
    int fd,
    uint64_t payload_file_off,
    uint32_t payload_len,
    uint32_t raw_fmt,
    uint32_t width,
    uint32_t height,
    void *p_DstMetalBuffer,
    const OfxRenderParams &params);

void render_bayer_to_ofx_cpu_window(
    const uint16_t *bayer,
    float *dst_base_rgba32f,
    int bounds_x1,
    int bounds_y1,
    int win_x1,
    int win_y1,
    int win_x2,
    int win_y2,
    const OfxRenderParams &params);

bool apply_filter_grade_metal(
    void *p_MetalCmdQ,
    const void *p_SrcMetalBuffer,
    void *p_DstMetalBuffer,
    const OfxRenderParams &params);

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
    const OfxRenderParams &params);

} // namespace sraw_ofx
