#pragma once
/*
 * Sony BIONZ XR 12-bit SRAW v3 (.SRAW) Container, RDC6 / RAW16 Bayer Codec,
 * Multi-Threaded Malvar-He-Cutler Demosaicing, S-Log3 / Rec.709 Color Pipeline,
 * and Companion Broadcast WAV Audio Reader.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

namespace sraw {

static constexpr uint32_t kFrameMagicFRM3 = 0x334D5246U; // "FRM3" LE
static constexpr uint32_t kChunkMagicAUD3 = 0x33445541U; // "AUD3" LE (embedded 48 kHz PCM audio chunk)
static constexpr uint32_t kPrefsMagicSRWP = 0x53525750U; // "SRWP" LE (Premiere Source Settings prefs)
static constexpr uint32_t kRdc7Magic      = 0x37434452U; // "RDC7" LE (12-bit VBR SRAW LT v3 payload)
static constexpr uint32_t kDefaultHeaderBytes = 4096U;
static constexpr uint32_t kMinHeaderBytes = 416U;
static constexpr uint32_t kMaxHeaderBytes = 65536U;
static constexpr uint32_t kDefaultFrameHdrBytes = 64U;

enum ColorOutputMode : uint32_t {
    COLOR_REC709_SCENE = 0,       // Sony S-Cinetone inspired Filmic Rec.709 (smooth highlight roll-off)
    COLOR_SLOG3_SGAMUT3_CINE = 1, // Sony S-Log3 / S-Gamut3.Cine (18% gray = 41% IRE) for LUT / Cine EI grading
    COLOR_LINEAR_REC709 = 2,      // Linear scene-referred Rec.709 primaries (32-bit float)
    COLOR_REC709_STD = 3,         // Standard ITU-R BT.709 OETF with soft highlight knee
};

// Sony IMX510 12-bit ADC full-well to scene-linear normalization (18% middle gray = 0.050 ADC -> 0.18 scene linear = +4.32 EV headroom)
static constexpr float kSonySensorBaseLinearScale = 3.60f;

// Persistent per-clip RAW Source Settings stored inside Premiere Pro projects (.prproj).
// Version 2 (320 bytes) is layout-compatible with Version 1 (first 64 bytes) and adds ISO, Contrast, Saturation & .cube 3D LUT support.
static constexpr int32_t kRawSettingsV1Bytes = 64;

struct RawDecodeSettings {
    uint32_t magic              = kPrefsMagicSRWP;
    uint32_t version            = 2U;
    uint32_t color_space        = 0U;      // 0 = Auto (S-Cinetone / S-Log3), 1 = Sony S-Cinetone, 2 = S-Log3 / S-Gamut3.Cine, 3 = Linear Rec.709, 4 = Rec.709 Standard
    float    exposure_ev        = 0.0f;    // -6.0 .. +6.0 EV (12-bit linear RAW exposure gain)
    float    wb_kelvin          = 5500.0f; // 2000 .. 12000 K
    float    wb_tint            = 0.0f;    // -100 .. +100 (Green <-> Magenta)
    float    highlight_recovery = 1.0f;    // 0.0 .. 1.0 (channel-correlated highlight reconstruction)
    uint32_t use_as_shot_wb     = 1U;      // 1 = As Shot camera WB, 0 = Custom Kelvin + Tint
    uint32_t use_metal_gpu      = 1U;      // 1 = Apple Metal GPU Compute, 0 = Multi-core CPU GCD
    uint32_t revision           = 1U;      // Bumped on edit to guarantee Premiere PPixCache invalidation
    float    lut_intensity      = 1.0f;    // 0.0 .. 1.0 (3D LUT blend intensity)
    uint32_t lut_enabled        = 0U;      // 1 = Apply .cube 3D LUT when lut_path[0] != '\0'
    uint32_t preview_frame      = 0U;      // Last scrubbed preview frame inside Source Settings
    uint32_t target_iso         = 0U;      // 0 = As Shot ISO, or 80 .. 102400 (true RAW ISO gain = target_iso / clip.iso)
    float    contrast           = 0.0f;    // -100.0 .. +100.0 (pivot around middle gray)
    float    saturation         = 0.0f;    // -100.0 .. +100.0 (luma-preserving chroma gain)
    char     lut_path[256]      = {0};     // Optional UTF-8 path to .cube 3D LUT file (v2+)
};
static_assert(sizeof(RawDecodeSettings) == 320, "RawDecodeSettings v2 must remain 320 bytes");

static inline uint32_t rd_u32(const uint8_t *p);

static inline bool is_valid_raw_settings(const void *prefs, int32_t prefs_len) {
    if (!prefs || prefs_len < kRawSettingsV1Bytes) return false;
    const auto *b = static_cast<const uint8_t *>(prefs);
    uint32_t magic = rd_u32(b + 0);
    uint32_t ver   = rd_u32(b + 4);
    return (magic == kPrefsMagicSRWP && (ver == 1U || ver == 2U));
}

static inline void init_default_raw_settings(RawDecodeSettings &s, uint32_t clip_wb_kelvin) {
    s = RawDecodeSettings{};
    s.magic              = kPrefsMagicSRWP;
    s.version            = 2U;
    s.color_space        = 0U; // Auto
    s.exposure_ev        = 0.0f;
    s.wb_kelvin          = static_cast<float>((clip_wb_kelvin >= 2000U && clip_wb_kelvin <= 12000U) ? clip_wb_kelvin : 5500U);
    s.wb_tint            = 0.0f;
    s.highlight_recovery = 1.0f;
    s.use_as_shot_wb     = 1U;
    s.use_metal_gpu      = 1U;
    s.revision           = 1U;
    s.lut_intensity      = 1.0f;
    s.lut_enabled        = 0U;
    s.preview_frame      = 0U;
}

static inline bool unpack_raw_settings(
    const void *prefs,
    int32_t prefs_len,
    uint32_t clip_wb_kelvin,
    RawDecodeSettings &out)
{
    init_default_raw_settings(out, clip_wb_kelvin);
    if (!is_valid_raw_settings(prefs, prefs_len)) return false;
    std::memcpy(&out, prefs, std::min<size_t>(static_cast<size_t>(prefs_len), sizeof(RawDecodeSettings)));
    if (out.version < 2U || prefs_len < static_cast<int32_t>(sizeof(RawDecodeSettings))) {
        out.version       = 2U;
        out.lut_intensity = 1.0f;
        out.lut_enabled   = 0U;
        out.preview_frame = 0U;
        out.target_iso    = 0U;
        out.contrast      = 0.0f;
        out.saturation    = 0.0f;
        std::memset(out.lut_path, 0, sizeof(out.lut_path));
    } else {
        out.lut_path[sizeof(out.lut_path) - 1] = '\0';
        if (!std::isfinite(out.lut_intensity)) out.lut_intensity = 1.0f;
        out.lut_intensity = std::clamp(out.lut_intensity, 0.0f, 1.0f);
        if (out.target_iso > 409600U) out.target_iso = 0U;
        if (!std::isfinite(out.contrast)) out.contrast = 0.0f;
        if (!std::isfinite(out.saturation)) out.saturation = 0.0f;
        out.contrast   = std::clamp(out.contrast, -100.0f, 100.0f);
        out.saturation = std::clamp(out.saturation, -100.0f, 100.0f);
    }
    return true;
}

struct ImuSample {
    uint64_t timestamp_ns = 0;
    float    gx = 0.0f;
    float    gy = 0.0f;
    float    gz = 0.0f;
    float    ax = 0.0f;
    float    ay = 0.0f;
    float    az = 0.0f;
};
static_assert(sizeof(ImuSample) == 32, "ImuSample must be 32 bytes");

// ---------- Adobe / Resolve .cube 3D LUT Parser & Domain-Aware Trilinear Sampler ----------

struct CubeLut3D {
    bool               valid = false;
    std::string        path;
    std::string        title;
    time_t             mtime = 0;
    uint32_t           size  = 0; // N in 2..129 (e.g. 17, 33, 65)
    float              domain_min[3] = {0.0f, 0.0f, 0.0f};
    float              domain_max[3] = {1.0f, 1.0f, 1.0f};
    std::vector<float> rgba; // N * N * N * 4 floats (R fastest, G middle, B slowest)

    void sample_trilinear(float r, float g, float b, float mix, float &out_r, float &out_g, float &out_b) const {
        if (!valid || size < 2U || mix <= 0.0f) {
            out_r = r; out_g = g; out_b = b;
            return;
        }
        const float nm1 = static_cast<float>(size - 1U);
        auto norm_axis = [&](float v, int c) -> float {
            float span = domain_max[c] - domain_min[c];
            float u = (std::fabs(span) > 1e-6f) ? ((v - domain_min[c]) / span) : v;
            return std::clamp(u, 0.0f, 1.0f) * nm1;
        };
        float fr = norm_axis(r, 0);
        float fg = norm_axis(g, 1);
        float fb = norm_axis(b, 2);

        uint32_t r0 = std::min<uint32_t>(static_cast<uint32_t>(fr), size - 1U);
        uint32_t g0 = std::min<uint32_t>(static_cast<uint32_t>(fg), size - 1U);
        uint32_t b0 = std::min<uint32_t>(static_cast<uint32_t>(fb), size - 1U);
        uint32_t r1 = std::min<uint32_t>(r0 + 1U, size - 1U);
        uint32_t g1 = std::min<uint32_t>(g0 + 1U, size - 1U);
        uint32_t b1 = std::min<uint32_t>(b0 + 1U, size - 1U);

        float tr = fr - static_cast<float>(r0);
        float tg = fg - static_cast<float>(g0);
        float tb = fb - static_cast<float>(b0);

        const size_t s1 = size;
        const size_t s2 = s1 * s1;
        auto at = [&](uint32_t ri, uint32_t gi, uint32_t bi) -> const float * {
            return rgba.data() + ((static_cast<size_t>(bi) * s2 + static_cast<size_t>(gi) * s1 + ri) * 4U);
        };

        const float *c000 = at(r0, g0, b0), *c100 = at(r1, g0, b0);
        const float *c010 = at(r0, g1, b0), *c110 = at(r1, g1, b0);
        const float *c001 = at(r0, g0, b1), *c101 = at(r1, g0, b1);
        const float *c011 = at(r0, g1, b1), *c111 = at(r1, g1, b1);

        float lr[3];
        for (int ch = 0; ch < 3; ++ch) {
            float c00 = c000[ch] + (c100[ch] - c000[ch]) * tr;
            float c10 = c010[ch] + (c110[ch] - c010[ch]) * tr;
            float c01 = c001[ch] + (c101[ch] - c001[ch]) * tr;
            float c11 = c011[ch] + (c111[ch] - c011[ch]) * tr;
            float c0  = c00 + (c10 - c00) * tg;
            float c1  = c01 + (c11 - c01) * tg;
            lr[ch]    = c0 + (c1 - c0) * tb;
        }
        float m = std::clamp(mix, 0.0f, 1.0f);
        out_r = r + (lr[0] - r) * m;
        out_g = g + (lr[1] - g) * m;
        out_b = b + (lr[2] - b) * m;
    }
};

static inline bool load_cube_lut_3d(const std::string &path, CubeLut3D &out) {
    out = CubeLut3D{};
    if (path.empty()) return false;
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || st.st_size < 16 || st.st_size > (64LL << 20)) {
        return false;
    }
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    out.path  = path;
    out.mtime = st.st_mtime;

    char line[1024];
    size_t expected_entries = 0;
    size_t read_entries     = 0;

    while (std::fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '\0' || *p == '#') continue;

        if (std::strncmp(p, "TITLE", 5) == 0 && (p[5] == ' ' || p[5] == '\t' || p[5] == '"')) {
            const char *q1 = std::strchr(p + 5, '"');
            const char *q2 = q1 ? std::strchr(q1 + 1, '"') : nullptr;
            if (q1 && q2 && q2 > q1 + 1) {
                out.title.assign(q1 + 1, static_cast<size_t>(q2 - q1 - 1));
            }
            continue;
        }
        if (std::strncmp(p, "LUT_3D_SIZE", 11) == 0) {
            int n = std::atoi(p + 11);
            if (n < 2 || n > 129) {
                std::fclose(fp);
                return false;
            }
            out.size = static_cast<uint32_t>(n);
            expected_entries = static_cast<size_t>(n) * static_cast<size_t>(n) * static_cast<size_t>(n);
            out.rgba.resize(expected_entries * 4U, 1.0f);
            continue;
        }
        if (std::strncmp(p, "LUT_1D_SIZE", 11) == 0) {
            std::fclose(fp);
            return false; // 3D LUTs only
        }
        if (std::strncmp(p, "DOMAIN_MIN", 10) == 0) {
            float a = 0.0f, b = 0.0f, c = 0.0f;
            if (std::sscanf(p + 10, "%f %f %f", &a, &b, &c) == 3) {
                out.domain_min[0] = a; out.domain_min[1] = b; out.domain_min[2] = c;
            }
            continue;
        }
        if (std::strncmp(p, "DOMAIN_MAX", 10) == 0) {
            float a = 1.0f, b = 1.0f, c = 1.0f;
            if (std::sscanf(p + 10, "%f %f %f", &a, &b, &c) == 3) {
                out.domain_max[0] = a; out.domain_max[1] = b; out.domain_max[2] = c;
            }
            continue;
        }
        if (std::strncmp(p, "LUT_3D_INPUT_RANGE", 18) == 0) {
            float lo = 0.0f, hi = 1.0f;
            if (std::sscanf(p + 18, "%f %f", &lo, &hi) == 2 && hi > lo) {
                out.domain_min[0] = out.domain_min[1] = out.domain_min[2] = lo;
                out.domain_max[0] = out.domain_max[1] = out.domain_max[2] = hi;
            }
            continue;
        }

        if (expected_entries > 0 && read_entries < expected_entries) {
            char *end1 = nullptr, *end2 = nullptr, *end3 = nullptr;
            float vr = std::strtof(p, &end1);
            if (end1 == p) continue;
            float vg = std::strtof(end1, &end2);
            if (end2 == end1) continue;
            float vb = std::strtof(end2, &end3);
            if (end3 == end2) continue;

            float *dst = out.rgba.data() + read_entries * 4U;
            dst[0] = vr;
            dst[1] = vg;
            dst[2] = vb;
            dst[3] = 1.0f;
            ++read_entries;
        }
    }
    std::fclose(fp);
    out.valid = (expected_entries > 0 && read_entries == expected_entries);
    return out.valid;
}

static inline std::shared_ptr<const CubeLut3D> get_cached_cube_lut(const RawDecodeSettings *settings) {
    if (!settings || settings->magic != kPrefsMagicSRWP || settings->version < 2U ||
        settings->lut_enabled == 0U || settings->lut_path[0] == '\0' || settings->lut_intensity <= 0.0f) {
        return nullptr;
    }
    std::string req_path(settings->lut_path, ::strnlen(settings->lut_path, sizeof(settings->lut_path)));
    struct stat st {};
    if (::stat(req_path.c_str(), &st) != 0) return nullptr;

    static std::mutex s_mu;
    static std::vector<std::shared_ptr<const CubeLut3D>> s_cache;

    {
        std::lock_guard<std::mutex> lk(s_mu);
        for (const auto &it : s_cache) {
            if (it && it->path == req_path && it->mtime == st.st_mtime) {
                return it;
            }
        }
    }

    auto loaded = std::make_shared<CubeLut3D>();
    if (!load_cube_lut_3d(req_path, *loaded)) return nullptr;

    {
        std::lock_guard<std::mutex> lk(s_mu);
        if (s_cache.size() >= 16U) s_cache.erase(s_cache.begin());
        s_cache.push_back(loaded);
    }
    return loaded;
}

struct FrameEntry {
    uint64_t file_offset = 0;
    uint32_t payload_len = 0;
    uint16_t gyro_bytes = 0;
    uint8_t  gyro_slots = 0;
    uint8_t  flags = 0;
};

struct AudioChunkEntry {
    uint64_t pcm_file_offset = 0; // byte offset of raw 16-bit stereo PCM inside .SRAW
    uint32_t pcm_bytes       = 0; // valid PCM bytes (multiple of block_align = 4)
    uint64_t raw_start_frame = 0; // cumulative sample-frame offset prior to lead trim
};

struct WavInfo {
    bool        valid = false;
    std::string path;
    uint32_t    sample_rate = 48000;
    uint16_t    channels = 2;
    uint16_t    bits_per_sample = 16;
    uint16_t    format_tag = 1; // 1 = PCM, 3 = IEEE float
    uint16_t    block_align = 4;
    uint64_t    data_offset = 0;
    uint64_t    data_bytes = 0;
    uint64_t    total_frames = 0;
};

struct Mp4PcmChunk {
    uint64_t file_offset = 0;
    uint64_t start_frame = 0;
    uint32_t frame_count = 0;
};

struct Mp4AudioInfo {
    bool                     valid           = false;
    std::string              path;
    uint32_t                 sample_rate     = 48000;
    uint16_t                 channels        = 2;
    uint16_t                 bits_per_sample = 16;
    uint16_t                 block_align     = 4;
    bool                     big_endian      = true;
    uint64_t                 total_frames    = 0;
    std::vector<Mp4PcmChunk> chunks;
};

struct ClipInfo {
    bool        valid = false;
    char        magic[9] = {0};
    uint32_t    version = 0;
    uint32_t    mode_key = 0;
    uint32_t    width = 0;
    uint32_t    height = 0;
    uint32_t    active_w = 0;
    uint32_t    active_h = 0;
    uint64_t    frame_bytes = 0;
    uint64_t    num_frames_hdr = 0;
    uint32_t    raw_fmt = 6; // 4 = RDC4 (legacy LT 60B/tile), 5 = RDC5 (SRAW LT v2 64B/tile), 6 = RDC6 (SRAW HQ 128B/tile), 13..16 = RAW16
    uint32_t    fps_num = 24000;
    uint32_t    fps_den = 1001;
    uint32_t    vfc_us = 0;
    uint32_t    header_size = kDefaultHeaderBytes;
    uint32_t    frame_hdr_size = kDefaultFrameHdrBytes;
    uint32_t    cfa = 0; // 0 = RGGB
    uint32_t    black_level = 512;
    uint32_t    white_level = 65535;
    uint32_t    bit_depth = 12;
    uint32_t    color_hint = 0; // bit0=WB_PREMULTIPLIED, bit1=SONY_FF_D65_MATRIX, bit2=SLOG3_SGAMUT3_CINE
    int32_t     sync_adjust_frames = 0;
    uint32_t    tc_packed = 0;
    uint64_t    bext_time_ref = 0;
    uint32_t    audio_sr = 48000;
    uint16_t    audio_ch = 2;
    uint16_t    audio_bits = 16;
    uint32_t    wb_kelvin = 5500;
    uint32_t    iso = 800;
    uint32_t    shutter_num = 1;
    uint32_t    shutter_den = 50;
    uint32_t    log_mode = 0;           // 0=Off/PP, 1=Flexible ISO, 2=Cine EI Quick, 3=Cine EI
    uint32_t    shutter_angle_mdeg = 0; // e.g. 180000 for 180.0 deg
    uint64_t    total_gyro_samples = 0;
    char        reel_name[33] = {0};
    char        wav_name[33] = {0};
    char        datetime_str[25] = {0};
    uint64_t    index_off = 0;
    uint64_t    aud_index_off = 0;
    uint64_t    aud_total_pcm_bytes = 0;
    uint32_t    aud_trim_lead_bytes = 0;
    uint64_t    file_size = 0;

    // Extended v1.5.0 SRAWEXT1 / Sony RTMD + M01.XML recording parameters
    bool        has_ext_meta = false;
    bool        from_companion_rtmd = false;
    uint32_t    ext_version = 0;
    uint32_t    f_number_x100 = 0;          // e.g. 351 -> f/3.5
    uint32_t    focal_length_x100 = 0;      // e.g. 2000 -> 20.0 mm
    uint32_t    focal_length_35mm_x100 = 0; // e.g. 2020 -> 20.2 mm
    uint32_t    focus_distance_mm = 0;      // e.g. 385 -> 0.39 m
    uint32_t    base_iso = 0;               // Hardware sensor Base ISO (e.g. 640, 800, 12800)
    uint32_t    exposure_index = 0;         // Rated Exposure Index / Cine EI (e.g. 200..51200)
    int16_t     wb_tint_gm = 0;
    int16_t     wb_shift_ab = 0;
    int16_t     exp_comp_x100 = 0;
    uint8_t     wb_mode = 0;                // 0=AWB, 1=Daylight, 2=Shade, 3=Cloudy, 4=Tungsten, 5..8=Fluor, 9+=Custom
    uint8_t     ae_mode = 0;
    uint8_t     ibis_mode = 0xFFU;          // 0=Off, 1=Standard, 2=Active, 0xFF=Unknown
    uint8_t     picture_profile = 0xFFU;
    uint16_t    isp_wb_r_q12 = 0;           // 4096 = 1.0
    uint16_t    isp_wb_g_q12 = 0;
    uint16_t    isp_wb_b_q12 = 0;
    char        lens_model[64] = {0};
    char        gamma_equation[32] = {0};
    char        color_primaries[32] = {0};
    char        camera_serial[32] = {0};

    std::vector<FrameEntry>      frames;
    std::vector<AudioChunkEntry> aud_chunks;
    uint64_t                     aud_raw_frames = 0;
    uint64_t                     aud_synced_frames = 0;
    WavInfo                      wav;
    Mp4AudioInfo                 mp4_aud;

    bool is_slog3_clip() const {
        return ((color_hint & 4U) != 0U) ||
               (std::strncmp(gamma_equation, "s-log3", 6) == 0) ||
               (std::strncmp(gamma_equation, "S-LOG3", 6) == 0);
    }
    bool is_scinetone_clip() const {
        return ((color_hint & 16U) != 0U) ||
               (std::strcmp(gamma_equation, "s-cinetone") == 0);
    }
    bool is_hlg_clip() const {
        return ((color_hint & 32U) != 0U) ||
               (std::strncmp(gamma_equation, "rec2100-hlg", 11) == 0) ||
               (std::strncmp(gamma_equation, "hlg", 3) == 0);
    }
    static uint32_t infer_dual_base_iso(uint32_t ref_iso, bool slog3, uint32_t lmode) {
        if (lmode == 2U || lmode == 3U) {
            return (ref_iso >= 12800U) ? 12800U : 800U;
        }
        if (slog3 || lmode == 1U) {
            return (ref_iso >= 16000U) ? 16000U : 800U;
        }
        return (ref_iso >= 12800U) ? 12800U : 640U;
    }
    uint32_t effective_base_iso() const {
        if (base_iso >= 40U && base_iso <= 512000U) return base_iso;
        uint32_t ref_iso = (iso >= 40U && iso <= 512000U) ? iso : (is_slog3_clip() ? 800U : 640U);
        return infer_dual_base_iso(ref_iso, is_slog3_clip(), log_mode);
    }
    uint32_t effective_exposure_index() const {
        if (exposure_index >= 40U && exposure_index <= 512000U) return exposure_index;
        return (iso >= 40U && iso <= 512000U) ? iso : (is_slog3_clip() ? 800U : 640U);
    }
    float cine_ei_ev_offset() const {
        uint32_t s_iso = (iso >= 40U && iso <= 512000U) ? iso : 0U;
        uint32_t e_iso = (exposure_index >= 40U && exposure_index <= 512000U) ? exposure_index : 0U;
        if (s_iso > 0U && e_iso > 0U && s_iso != e_iso) {
            return std::clamp(std::log2(static_cast<float>(e_iso) / static_cast<float>(s_iso)), -6.0f, 6.0f);
        }
        return 0.0f;
    }
    const char *wb_mode_label() const {
        if (!has_ext_meta && (color_hint & 8U) == 0U) return "Auto";
        switch (wb_mode) {
            case 0U: return "AWB";
            case 1U: return "Daylight";
            case 2U: return "Shade";
            case 3U: return "Cloudy";
            case 4U: return "Tungsten";
            case 5U: return "Fluor Warm";
            case 6U: return "Fluor Cool";
            case 7U: return "Fluor DayW";
            case 8U: return "Fluor DayL";
            default: return "Manual";
        }
    }
    const char *ibis_mode_label() const {
        switch (ibis_mode) {
            case 0U: return "IBIS Off";
            case 1U: return "IBIS Std";
            case 2U: return "IBIS Active";
            default: return "";
        }
    }
    const char *log_mode_label() const {
        switch (log_mode) {
            case 1U: return "Flexible ISO";
            case 2U: return "Cine EI Quick";
            case 3U: return "Cine EI";
            default: return "";
        }
    }
    std::string friendly_gamma_label() const {
        if (std::strcmp(gamma_equation, "s-log3-cine") == 0) return "S-Log3.Cine";
        if (std::strcmp(gamma_equation, "s-log3") == 0) return "S-Log3";
        if (std::strcmp(gamma_equation, "s-log2") == 0) return "S-Log2";
        if (std::strcmp(gamma_equation, "s-cinetone") == 0) return "S-Cinetone";
        if (std::strncmp(gamma_equation, "rec2100-hlg", 11) == 0 || std::strncmp(gamma_equation, "hlg", 3) == 0) return "HLG (BT.2100)";
        if (std::strcmp(gamma_equation, "rec709") == 0) return "Rec.709";
        if (gamma_equation[0] != '\0') return std::string(gamma_equation);
        if ((color_hint & 4U) != 0U) return "S-Log3";
        if ((color_hint & 16U) != 0U) return "S-Cinetone";
        if ((color_hint & 32U) != 0U) return "HLG (BT.2100)";
        return "Rec.709";
    }
    std::string friendly_primaries_label() const {
        if (std::strcmp(color_primaries, "s-gamut3-cine") == 0) return "S-Gamut3.Cine";
        if (std::strcmp(color_primaries, "s-gamut3") == 0) return "S-Gamut3";
        if (std::strcmp(color_primaries, "s-gamut") == 0) return "S-Gamut";
        if (std::strcmp(color_primaries, "rec2020") == 0) return "Rec.2020";
        if (std::strcmp(color_primaries, "rec709") == 0) return "Rec.709";
        if (color_primaries[0] != '\0') return std::string(color_primaries);
        if (is_slog3_clip()) return "S-Gamut3.Cine";
        if (is_hlg_clip()) return "Rec.2020";
        return "Rec.709";
    }

    bool has_embedded_audio() const {
        return !aud_chunks.empty() && aud_synced_frames > 0;
    }
    bool has_any_audio() const {
        return has_embedded_audio() || wav.valid || mp4_aud.valid;
    }
    uint32_t effective_audio_sr() const {
        if (has_embedded_audio()) return audio_sr ? audio_sr : 48000U;
        if (wav.valid) return wav.sample_rate;
        if (mp4_aud.valid) return mp4_aud.sample_rate;
        return 48000U;
    }
    uint16_t effective_audio_channels() const {
        if (has_embedded_audio()) return audio_ch ? audio_ch : 2U;
        if (wav.valid) return wav.channels;
        if (mp4_aud.valid) return mp4_aud.channels;
        return 2U;
    }
    uint64_t effective_audio_frames() const {
        if (has_embedded_audio()) return aud_synced_frames;
        if (wav.valid) return wav.total_frames;
        if (mp4_aud.valid) return mp4_aud.total_frames;
        return 0ULL;
    }
};

static inline uint16_t rd_u16(const uint8_t *p) {
    uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
static inline uint32_t rd_u32(const uint8_t *p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
static inline int32_t rd_i32(const uint8_t *p) {
    int32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
static inline uint64_t rd_u64(const uint8_t *p) {
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

static inline void wr_u16(uint8_t *p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }
static inline void wr_u32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }
static inline void wr_u64(uint8_t *p, uint64_t v) { std::memcpy(p, &v, sizeof(v)); }

static inline uint64_t fnv1a_64(const uint8_t *data, size_t len) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 0x00000100000001B3ULL;
    }
    return h;
}

static inline bool is_valid_sraw_magic(const uint8_t *m) {
    return (std::memcmp(m, "A7M4SRAW", 8) == 0 ||
            std::memcmp(m, "A7S3SRAW", 8) == 0 ||
            std::memcmp(m, "SONYSRAW", 8) == 0);
}

static inline bool is_valid_indx_magic(const uint8_t *m) {
    return (std::memcmp(m, "A7M4INDX", 8) == 0 ||
            std::memcmp(m, "A7S3INDX", 8) == 0 ||
            std::memcmp(m, "SONYINDX", 8) == 0);
}

static inline bool pread_exact(int fd, void *buf, size_t len, uint64_t off) {
    uint8_t *dst = static_cast<uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t got = ::pread(fd, dst + done, len - done, static_cast<off_t>(off + done));
        if (got <= 0) return false;
        done += static_cast<size_t>(got);
    }
    return true;
}

static inline void format_smpte_timecode(uint32_t tc_packed, uint32_t fps_num, uint32_t fps_den, char out[18]) {
    int tb = 24;
    if (fps_den > 0 && fps_num > 0) {
        tb = static_cast<int>((fps_num + fps_den / 2) / fps_den);
        if (tb >= 100) tb /= 2;
        if (tb < 1) tb = 1;
    }
    auto bcd2 = [](uint32_t byte_val, int max_v) -> int {
        int hi = static_cast<int>((byte_val >> 4) & 0xF);
        int lo = static_cast<int>(byte_val & 0xF);
        if (hi > 9) hi = 9;
        if (lo > 9) lo = 9;
        int v = hi * 10 + lo;
        return (v > max_v) ? max_v : v;
    };
    bool drop_frame = (tc_packed & 0x40U) != 0;
    int hh = bcd2((tc_packed >> 24) & 0xFFU, 23);
    int mm = bcd2((tc_packed >> 16) & 0xFFU, 59);
    int ss = bcd2((tc_packed >> 8) & 0xFFU, 59);
    int ff = bcd2(tc_packed & 0x3FU, tb - 1);
    std::snprintf(out, 18, "%02d:%02d:%02d%c%02d", hh, mm, ss, drop_frame ? ';' : ':', ff);
}

static inline uint16_t rd_be16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
static inline uint32_t rd_be32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}
static inline uint64_t rd_be64(const uint8_t *p) {
    return (static_cast<uint64_t>(rd_be32(p)) << 32) | rd_be32(p + 4);
}

// Parse hardware-synced uncompressed 48 kHz LPCM ('twos' / 'sowt' / 'in24' / 'lpcm') audio track
// from a companion Sony XAVC .MP4 recorded simultaneously alongside Cxxxx.SRAW.
static inline bool parse_mp4_pcm_audio(const std::string &mp4_path, Mp4AudioInfo &out) {
    out = Mp4AudioInfo{};
    int fd = ::open(mp4_path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < 64) {
        ::close(fd);
        return false;
    }
    uint64_t fsize = static_cast<uint64_t>(st.st_size);

    uint64_t moov_off = 0, moov_sz = 0;
    uint64_t pos = 0;
    while (pos + 8 <= fsize) {
        uint8_t bh[16];
        if (!pread_exact(fd, bh, 8, pos)) break;
        uint64_t bsz = rd_be32(bh);
        uint32_t hdr_len = 8U;
        if (bsz == 1ULL) {
            if (pos + 16 > fsize || !pread_exact(fd, bh + 8, 8, pos + 8)) break;
            bsz = rd_be64(bh + 8);
            hdr_len = 16U;
        } else if (bsz == 0ULL) {
            bsz = fsize - pos;
        }
        if (bsz < hdr_len || pos + bsz > fsize) break;
        if (std::memcmp(bh + 4, "moov", 4) == 0 && bsz <= (64ULL << 20)) {
            moov_off = pos + hdr_len;
            moov_sz  = bsz - hdr_len;
            break;
        }
        pos += bsz;
    }
    if (moov_sz < 16) {
        ::close(fd);
        return false;
    }
    std::vector<uint8_t> moov(static_cast<size_t>(moov_sz));
    if (!pread_exact(fd, moov.data(), moov.size(), moov_off)) {
        ::close(fd);
        return false;
    }
    ::close(fd);

    auto find_box = [&](size_t start, size_t end, const char tag[4], size_t &p_start, size_t &p_end, size_t *next_box = nullptr) -> bool {
        size_t cur = start;
        while (cur + 8 <= end) {
            uint64_t sz = rd_be32(moov.data() + cur);
            size_t hl = 8;
            if (sz == 1ULL) {
                if (cur + 16 > end) return false;
                sz = rd_be64(moov.data() + cur + 8);
                hl = 16;
            } else if (sz == 0ULL) {
                sz = end - cur;
            }
            if (sz < hl || cur + sz > end) return false;
            if (std::memcmp(moov.data() + cur + 4, tag, 4) == 0) {
                p_start = cur + hl;
                p_end   = cur + static_cast<size_t>(sz);
                if (next_box) *next_box = p_end;
                return true;
            }
            cur += static_cast<size_t>(sz);
        }
        return false;
    };

    size_t scan = 0;
    while (scan + 8 <= moov.size()) {
        size_t trak_s = 0, trak_e = 0, next_trak = 0;
        if (!find_box(scan, moov.size(), "trak", trak_s, trak_e, &next_trak)) break;
        scan = next_trak;

        size_t mdia_s = 0, mdia_e = 0, minf_s = 0, minf_e = 0, smhd_s = 0, smhd_e = 0, stbl_s = 0, stbl_e = 0;
        if (!find_box(trak_s, trak_e, "mdia", mdia_s, mdia_e)) continue;
        if (!find_box(mdia_s, mdia_e, "minf", minf_s, minf_e)) continue;
        if (!find_box(minf_s, minf_e, "smhd", smhd_s, smhd_e)) continue;
        if (!find_box(minf_s, minf_e, "stbl", stbl_s, stbl_e)) continue;

        uint32_t mdhd_sr = 48000U;
        size_t mdhd_s = 0, mdhd_e = 0;
        if (find_box(mdia_s, mdia_e, "mdhd", mdhd_s, mdhd_e) && mdhd_e - mdhd_s >= 16) {
            uint8_t ver = moov[mdhd_s];
            if (ver == 0 && mdhd_e - mdhd_s >= 16) mdhd_sr = rd_be32(moov.data() + mdhd_s + 12);
            else if (ver == 1 && mdhd_e - mdhd_s >= 24) mdhd_sr = rd_be32(moov.data() + mdhd_s + 20);
        }

        size_t stsd_s = 0, stsd_e = 0;
        if (!find_box(stbl_s, stbl_e, "stsd", stsd_s, stsd_e) || stsd_e - stsd_s < 44) continue;
        const uint8_t *ent = moov.data() + stsd_s + 8;
        uint32_t esz = rd_be32(ent);
        if (esz < 36 || stsd_s + 8 + esz > stsd_e) continue;

        bool is_be = true;
        uint16_t ch = rd_be16(ent + 24);
        uint16_t bps = rd_be16(ent + 26);
        uint32_t sr = rd_be32(ent + 32) >> 16;
        if (std::memcmp(ent + 4, "twos", 4) == 0) {
            is_be = true;
        } else if (std::memcmp(ent + 4, "sowt", 4) == 0) {
            is_be = false;
        } else if (std::memcmp(ent + 4, "in24", 4) == 0) {
            bps = 24;
            is_be = true;
        } else if (std::memcmp(ent + 4, "lpcm", 4) == 0) {
            is_be = true;
            if (esz >= 72) {
                bps = static_cast<uint16_t>(rd_be32(ent + 56));
                uint32_t flags = rd_be32(ent + 60);
                is_be = ((flags & 2U) != 0U);
            }
        } else {
            continue;
        }
        if (ch < 1 || ch > 8 || (bps != 16 && bps != 24)) continue;
        if (sr < 8000 || sr > 192000) sr = (mdhd_sr >= 8000 && mdhd_sr <= 192000) ? mdhd_sr : 48000U;

        size_t stsc_s = 0, stsc_e = 0, stsz_s = 0, stsz_e = 0, stco_s = 0, stco_e = 0;
        if (!find_box(stbl_s, stbl_e, "stsc", stsc_s, stsc_e) || stsc_e - stsc_s < 8) continue;
        if (!find_box(stbl_s, stbl_e, "stsz", stsz_s, stsz_e) || stsz_e - stsz_s < 12) continue;
        bool is_co64 = false;
        if (!find_box(stbl_s, stbl_e, "stco", stco_s, stco_e)) {
            if (!find_box(stbl_s, stbl_e, "co64", stco_s, stco_e)) continue;
            is_co64 = true;
        }
        if (stco_e - stco_s < 8) continue;

        uint32_t stsc_cnt = rd_be32(moov.data() + stsc_s + 4);
        if (stsc_cnt == 0 || stsc_s + 8 + static_cast<size_t>(stsc_cnt) * 12U > stsc_e) continue;
        uint32_t total_samples = rd_be32(moov.data() + stsz_s + 8);
        uint32_t chunk_cnt = rd_be32(moov.data() + stco_s + 4);
        size_t co_bytes = static_cast<size_t>(chunk_cnt) * (is_co64 ? 8U : 4U);
        if (chunk_cnt == 0 || chunk_cnt > 1000000U || stco_s + 8 + co_bytes > stco_e) continue;

        uint16_t blk = static_cast<uint16_t>(ch * (bps / 8U));
        out.chunks.clear();
        out.chunks.reserve(chunk_cnt);
        uint64_t cum_frames = 0;
        uint32_t stsc_idx = 0;
        for (uint32_t ci = 0; ci < chunk_cnt; ++ci) {
            uint32_t chunk_1based = ci + 1U;
            while (stsc_idx + 1U < stsc_cnt) {
                uint32_t next_first = rd_be32(moov.data() + stsc_s + 8 + (stsc_idx + 1U) * 12U);
                if (next_first <= chunk_1based) ++stsc_idx;
                else break;
            }
            uint32_t spc = rd_be32(moov.data() + stsc_s + 8 + stsc_idx * 12U + 4U);
            if (spc == 0) continue;
            if (total_samples > 0 && cum_frames + spc > total_samples) {
                spc = (total_samples > cum_frames) ? static_cast<uint32_t>(total_samples - cum_frames) : 0U;
            }
            if (spc == 0) break;
            uint64_t coff = is_co64 ? rd_be64(moov.data() + stco_s + 8 + static_cast<size_t>(ci) * 8U)
                                    : static_cast<uint64_t>(rd_be32(moov.data() + stco_s + 8 + static_cast<size_t>(ci) * 4U));
            if (coff + static_cast<uint64_t>(spc) * blk > fsize) break;
            out.chunks.push_back({coff, cum_frames, spc});
            cum_frames += spc;
        }
        if (cum_frames > 0 && !out.chunks.empty()) {
            out.path            = mp4_path;
            out.sample_rate     = sr;
            out.channels        = ch;
            out.bits_per_sample = bps;
            out.block_align     = blk;
            out.big_endian      = is_be;
            out.total_frames    = cum_frames;
            out.valid           = true;
            return true;
        }
    }
    return false;
}

static inline bool parse_wav_file(const std::string &wav_path, WavInfo &out) {
    out = WavInfo{};
    int fd = ::open(wav_path.c_str(), O_RDONLY);
    if (fd < 0) return false;

    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < 44) {
        ::close(fd);
        return false;
    }
    uint64_t fsize = static_cast<uint64_t>(st.st_size);
    uint8_t riff[12];
    if (!pread_exact(fd, riff, 12, 0) ||
        (std::memcmp(riff, "RIFF", 4) != 0 && std::memcmp(riff, "RF64", 4) != 0) ||
        std::memcmp(riff + 8, "WAVE", 4) != 0) {
        ::close(fd);
        return false;
    }

    uint64_t pos = 12;
    uint64_t rf64_data_size = 0;
    bool got_fmt = false;
    bool got_data = false;

    while (pos + 8 <= fsize) {
        uint8_t chdr[8];
        if (!pread_exact(fd, chdr, 8, pos)) break;
        uint32_t csize = rd_u32(chdr + 4);
        uint64_t payload_off = pos + 8;

        if (std::memcmp(chdr, "ds64", 4) == 0 && csize >= 24 && payload_off + 24 <= fsize) {
            uint8_t ds64[24];
            if (pread_exact(fd, ds64, 24, payload_off)) {
                rf64_data_size = rd_u64(ds64 + 8);
            }
        } else if (std::memcmp(chdr, "fmt ", 4) == 0 && csize >= 16 && payload_off + csize <= fsize) {
            uint8_t fmt[40] = {0};
            size_t to_read = std::min<size_t>(csize, sizeof(fmt));
            if (pread_exact(fd, fmt, to_read, payload_off)) {
                uint16_t tag = rd_u16(fmt + 0);
                uint16_t ch  = rd_u16(fmt + 2);
                uint32_t sr  = rd_u32(fmt + 4);
                uint16_t blk = rd_u16(fmt + 12);
                uint16_t bps = rd_u16(fmt + 14);
                if (tag == 0xFFFEU && to_read >= 40) { // WAVE_FORMAT_EXTENSIBLE
                    tag = rd_u16(fmt + 24);
                }
                if ((tag == 1U || tag == 3U) && ch >= 1 && ch <= 16 && sr >= 8000 && sr <= 192000 &&
                    (bps == 16 || bps == 24 || bps == 32)) {
                    out.format_tag = tag;
                    out.channels = ch;
                    out.sample_rate = sr;
                    out.bits_per_sample = bps;
                    out.block_align = (blk > 0) ? blk : static_cast<uint16_t>(ch * (bps / 8));
                    got_fmt = true;
                }
            }
        } else if (std::memcmp(chdr, "data", 4) == 0) {
            uint64_t dsz = (csize == 0xFFFFFFFFU && rf64_data_size > 0) ? rf64_data_size : (uint64_t)csize;
            if (payload_off + dsz > fsize) {
                dsz = fsize - payload_off;
            }
            out.data_offset = payload_off;
            out.data_bytes = dsz;
            got_data = true;
            break;
        }
        uint64_t adv = static_cast<uint64_t>(csize) + (csize & 1U);
        pos = payload_off + adv;
    }

    ::close(fd);
    if (!got_fmt || !got_data || out.block_align == 0) return false;
    out.total_frames = out.data_bytes / out.block_align;
    out.path = wav_path;
    out.valid = (out.total_frames > 0);
    return out.valid;
}

static inline std::string sanitize_companion_name(const char *raw_name) {
    if (!raw_name || !raw_name[0]) return {};
    std::string s(raw_name);
    if (s.find('/') != std::string::npos || s.find('\\') != std::string::npos || s.find("..") != std::string::npos) {
        return {};
    }
    return s;
}

static inline uint32_t estimate_camlv_clip_awb_kelvin(int fd, const ClipInfo &ci);

static inline uint32_t decode_rdd18_fnumber_x100(uint16_t raw_be) {
    if (raw_be == 0U || raw_be == 0xFFFFU) return 0U;
    double fn = std::pow(2.0, 8.0 * (1.0 - static_cast<double>(raw_be) / 65536.0));
    if (!std::isfinite(fn) || fn < 0.5 || fn > 512.0) return 0U;
    return static_cast<uint32_t>(std::lround(fn * 100.0));
}

static inline uint32_t decode_rdd18_dist_mm_x100(uint16_t raw_be) {
    uint32_t mant = static_cast<uint32_t>(raw_be & 0x0FFFU);
    if (mant == 0U || raw_be == 0xFFFFU) return 0U;
    int exp10 = static_cast<int>((raw_be >> 12) & 0x0FU) - 11;
    double val = static_cast<double>(mant) * std::pow(10.0, static_cast<double>(exp10));
    if (!std::isfinite(val) || val <= 0.0 || val > 4.0e9) return 0U;
    return static_cast<uint32_t>(std::lround(val));
}

static inline void apply_gamma_flags_to_color_hint(ClipInfo &info) {
    if (std::strncmp(info.gamma_equation, "s-log3", 6) == 0) {
        info.color_hint |= (1U << 2);
    } else if (std::strcmp(info.gamma_equation, "s-cinetone") == 0) {
        info.color_hint |= (1U << 4);
    } else if (std::strncmp(info.gamma_equation, "rec2100-hlg", 11) == 0 ||
               std::strncmp(info.gamma_equation, "hlg", 3) == 0) {
        info.color_hint |= (1U << 5);
    } else if (std::strncmp(info.gamma_equation, "s-log2", 6) == 0) {
        info.color_hint |= (1U << 6);
    }
}

static inline bool parse_sraw_ext1_block(const uint8_t *hdr, size_t hdr_len, ClipInfo &info) {
    if (!hdr || hdr_len < 768U || std::memcmp(hdr + 512U, "SRAWEXT1", 8U) != 0) {
        return false;
    }
    const uint8_t *ext = hdr + 512U;
    uint32_t ver = rd_u32(ext + 8U);
    if (ver == 0U || ver > 16U) return false;

    info.has_ext_meta           = true;
    info.ext_version            = ver;
    info.f_number_x100          = rd_u32(ext + 12U);
    info.focal_length_x100      = rd_u32(ext + 16U);
    info.focal_length_35mm_x100 = rd_u32(ext + 20U);
    info.focus_distance_mm      = rd_u32(ext + 24U);
    info.base_iso               = rd_u32(ext + 28U);
    info.exposure_index         = rd_u32(ext + 32U);
    info.wb_tint_gm             = static_cast<int16_t>(rd_u16(ext + 36U));
    info.wb_shift_ab            = static_cast<int16_t>(rd_u16(ext + 38U));
    info.wb_mode                = ext[40U];
    info.ae_mode                = ext[41U];
    info.ibis_mode              = ext[42U];
    info.picture_profile        = ext[43U];
    info.isp_wb_r_q12           = rd_u16(ext + 44U);
    info.isp_wb_g_q12           = rd_u16(ext + 46U);
    info.isp_wb_b_q12           = rd_u16(ext + 48U);
    info.exp_comp_x100          = static_cast<int16_t>(rd_u16(ext + 50U));
    std::memcpy(info.lens_model,      ext + 52U,  63U); info.lens_model[63]      = '\0';
    std::memcpy(info.gamma_equation,  ext + 116U, 31U); info.gamma_equation[31]  = '\0';
    std::memcpy(info.color_primaries, ext + 148U, 31U); info.color_primaries[31] = '\0';
    std::memcpy(info.camera_serial,   ext + 180U, 31U); info.camera_serial[31]   = '\0';
    apply_gamma_flags_to_color_hint(info);
    return true;
}

static inline uint64_t find_mp4_rtmd_sample0_offset(int fd, uint64_t fsize) {
    // Fast path: Sony libmpr.so always places rtmd Sample 0 right after the 128 KiB header (0x20000)
    if (fsize >= 0x20040ULL) {
        uint8_t probe[96];
        if (pread_exact(fd, probe, sizeof(probe), 0x20000ULL)) {
            uint16_t hlen = rd_be16(probe);
            if (hlen >= 8U && hlen + 16U <= sizeof(probe) &&
                std::memcmp(probe + hlen, "\x06\x0e\x2b\x34\x02\x53", 6U) == 0) {
                return 0x20000ULL;
            }
        }
    }

    // Fallback: locate moov -> trak ('rtmd') -> stco/co64[0]
    uint64_t moov_off = 0ULL, moov_sz = 0ULL, pos = 0ULL;
    while (pos + 8ULL <= fsize) {
        uint8_t bh[16];
        if (!pread_exact(fd, bh, 8U, pos)) break;
        uint64_t bsz = rd_be32(bh);
        uint32_t hl  = 8U;
        if (bsz == 1ULL) {
            if (pos + 16ULL > fsize || !pread_exact(fd, bh + 8U, 8U, pos + 8ULL)) break;
            bsz = rd_be64(bh + 8U);
            hl  = 16U;
        } else if (bsz == 0ULL) {
            bsz = fsize - pos;
        }
        if (bsz < hl || pos + bsz > fsize) break;
        if (std::memcmp(bh + 4U, "moov", 4U) == 0 && bsz <= (64ULL << 20)) {
            moov_off = pos + hl;
            moov_sz  = bsz - hl;
            break;
        }
        pos += bsz;
    }
    if (moov_sz < 16ULL) return 0ULL;
    std::vector<uint8_t> moov(static_cast<size_t>(moov_sz));
    if (!pread_exact(fd, moov.data(), moov.size(), moov_off)) return 0ULL;

    auto find_box = [&](size_t s, size_t e, const char tag[4], size_t &ps, size_t &pe, size_t *nxt = nullptr) -> bool {
        size_t c = s;
        while (c + 8U <= e) {
            uint64_t sz = rd_be32(moov.data() + c);
            size_t hl = 8U;
            if (sz == 1ULL) {
                if (c + 16U > e) return false;
                sz = rd_be64(moov.data() + c + 8U);
                hl = 16U;
            } else if (sz == 0ULL) {
                sz = e - c;
            }
            if (sz < hl || c + sz > e) return false;
            if (std::memcmp(moov.data() + c + 4U, tag, 4U) == 0) {
                ps = c + hl;
                pe = c + static_cast<size_t>(sz);
                if (nxt) *nxt = pe;
                return true;
            }
            c += static_cast<size_t>(sz);
        }
        return false;
    };

    size_t scan = 0U;
    while (scan + 8U <= moov.size()) {
        size_t ts = 0, te = 0, nxt = 0;
        if (!find_box(scan, moov.size(), "trak", ts, te, &nxt)) break;
        scan = nxt;
        size_t mds = 0, mde = 0, mis = 0, mie = 0, sts = 0, ste = 0, sds = 0, sde = 0;
        if (!find_box(ts, te, "mdia", mds, mde)) continue;
        if (!find_box(mds, mde, "minf", mis, mie)) continue;
        if (!find_box(mis, mie, "stbl", sts, ste)) continue;
        if (!find_box(sts, ste, "stsd", sds, sde) || sde - sds < 16U) continue;
        if (std::memcmp(moov.data() + sds + 12U, "rtmd", 4U) != 0) continue;
        size_t cos = 0, coe = 0;
        if (find_box(sts, ste, "stco", cos, coe) && coe - cos >= 12U && rd_be32(moov.data() + cos + 4U) >= 1U) {
            return rd_be32(moov.data() + cos + 8U);
        }
        if (find_box(sts, ste, "co64", cos, coe) && coe - cos >= 16U && rd_be32(moov.data() + cos + 4U) >= 1U) {
            return rd_be64(moov.data() + cos + 8U);
        }
    }
    return 0ULL;
}

static inline void enrich_clip_info_from_companion_sony_media(
    const std::string &dir,
    const std::string &stem,
    ClipInfo &info)
{
    bool got_any = false;
    uint32_t xml_ltc_bcd = 0U;
    uint32_t rtmd_fps_num = 0U, rtmd_fps_den = 0U;

    // 1. Companion NonRealTimeMeta XML (<stem>M01.XML)
    const std::string xml_cands[2] = { dir + stem + "M01.XML", dir + stem + "m01.xml" };
    for (const auto &xp : xml_cands) {
        int xfd = ::open(xp.c_str(), O_RDONLY);
        if (xfd < 0) continue;
        char xbuf[8192] = {0};
        ssize_t xgot = ::pread(xfd, xbuf, sizeof(xbuf) - 1U, 0);
        ::close(xfd);
        if (xgot <= 32) continue;
        std::string xml(xbuf, static_cast<size_t>(xgot));

        auto extract_attr = [&](const char *anchor, const char *attr) -> std::string {
            size_t p = xml.find(anchor);
            if (p == std::string::npos) return {};
            size_t gt = xml.find('>', p);
            if (gt == std::string::npos) return {};
            std::string key = std::string(attr) + "=\"";
            size_t k = xml.find(key, p);
            if (k == std::string::npos || k >= gt) return {};
            size_t v0 = k + key.size();
            size_t v1 = xml.find('"', v0);
            if (v1 == std::string::npos || v1 > gt) return {};
            return xml.substr(v0, v1 - v0);
        };

        if (info.lens_model[0] == '\0') {
            std::string lm = extract_attr("<Lens", "modelName");
            if (!lm.empty()) {
                std::snprintf(info.lens_model, sizeof(info.lens_model), "%s", lm.c_str());
                got_any = true;
            }
        }
        if (info.gamma_equation[0] == '\0') {
            std::string ge = extract_attr("name=\"CaptureGammaEquation\"", "value");
            if (!ge.empty()) {
                std::snprintf(info.gamma_equation, sizeof(info.gamma_equation), "%s", ge.c_str());
                apply_gamma_flags_to_color_hint(info);
                got_any = true;
            }
        }
        if (info.color_primaries[0] == '\0') {
            std::string cp = extract_attr("name=\"CaptureColorPrimaries\"", "value");
            if (!cp.empty()) {
                std::snprintf(info.color_primaries, sizeof(info.color_primaries), "%s", cp.c_str());
                got_any = true;
            }
        }
        std::string ltc = extract_attr("<LtcChange frameCount=\"0\"", "value");
        if (ltc.size() == 8U) {
            unsigned int ff = 0, ss = 0, mm = 0, hh = 0;
            if (std::sscanf(ltc.c_str(), "%02x%02x%02x%02x", &ff, &ss, &mm, &hh) == 4) {
                xml_ltc_bcd = ((hh & 0xFFU) << 24) | ((mm & 0xFFU) << 16) | ((ss & 0xFFU) << 8) | (ff & 0xFFU);
            }
        }
        break;
    }

    // 2. Companion Sony XAVC .MP4 RTMD Sample 0 (SMPTE RDD 18)
    const std::string mp4_cands[2] = { dir + stem + ".MP4", dir + stem + ".mp4" };
    for (const auto &mp : mp4_cands) {
        int mfd = ::open(mp.c_str(), O_RDONLY);
        if (mfd < 0) continue;
        struct stat mst {};
        if (::fstat(mfd, &mst) != 0 || mst.st_size < 1024) {
            ::close(mfd);
            continue;
        }
        uint64_t fsz = static_cast<uint64_t>(mst.st_size);
        uint64_t rtmd_off = find_mp4_rtmd_sample0_offset(mfd, fsz);
        if (rtmd_off == 0ULL || rtmd_off + 64ULL > fsz) {
            ::close(mfd);
            continue;
        }
        size_t to_read = static_cast<size_t>(std::min<uint64_t>(16384ULL, fsz - rtmd_off));
        std::vector<uint8_t> rbuf(to_read);
        ssize_t rgot = ::pread(mfd, rbuf.data(), to_read, static_cast<off_t>(rtmd_off));
        ::close(mfd);
        if (rgot < 64) continue;

        size_t rlen = static_cast<size_t>(rgot);
        size_t off  = rd_be16(rbuf.data());
        if (off + 20U > rlen || std::memcmp(rbuf.data() + off, "\x06\x0e\x2b\x34\x02\x53", 6U) != 0) {
            off = rlen;
            for (size_t s = 0U; s + 20U <= rlen && s < 512U; ++s) {
                if (std::memcmp(rbuf.data() + s, "\x06\x0e\x2b\x34\x02\x53", 6U) == 0) {
                    off = s;
                    break;
                }
            }
        }

        uint16_t b_fallback_q12 = 0U;
        while (off + 20U <= rlen && std::memcmp(rbuf.data() + off, "\x06\x0e\x2b\x34", 4U) == 0) {
            uint8_t lb = rbuf[off + 16U];
            size_t klen = 0U, hlen = 17U;
            if ((lb & 0x80U) == 0U) {
                klen = lb;
            } else {
                size_t nb = lb & 0x7FU;
                if (nb == 0U || nb > 4U || off + 17U + nb > rlen) break;
                for (size_t b = 0U; b < nb; ++b) klen = (klen << 8) | rbuf[off + 17U + b];
                hlen = 17U + nb;
            }
            if (off + hlen > rlen) break;
            size_t kend = std::min(rlen, off + hlen + klen);

            if (std::memcmp(rbuf.data() + off + 4U, "\x02\x53\x01\x01", 4U) == 0) {
                size_t cur = off + hlen;
                while (cur + 4U <= kend) {
                    uint16_t tag  = rd_be16(rbuf.data() + cur);
                    uint16_t ilen = rd_be16(rbuf.data() + cur + 2U);
                    if (cur + 4U + ilen > kend) break;
                    const uint8_t *vp = rbuf.data() + cur + 4U;

                    if (tag == 0x8000U && ilen == 2U && info.f_number_x100 == 0U) {
                        uint32_t fn = decode_rdd18_fnumber_x100(rd_be16(vp));
                        if (fn > 0U) { info.f_number_x100 = fn; got_any = true; }
                    } else if (tag == 0x8001U && ilen == 2U && info.focus_distance_mm == 0U) {
                        uint32_t fd_x100 = decode_rdd18_dist_mm_x100(rd_be16(vp));
                        if (fd_x100 > 0U) { info.focus_distance_mm = (fd_x100 + 50U) / 100U; got_any = true; }
                    } else if (tag == 0x8004U && ilen == 2U && info.focal_length_35mm_x100 == 0U) {
                        uint32_t fl35 = decode_rdd18_dist_mm_x100(rd_be16(vp));
                        if (fl35 > 0U) { info.focal_length_35mm_x100 = fl35; got_any = true; }
                    } else if (tag == 0x8005U && ilen == 2U && info.focal_length_x100 == 0U) {
                        uint32_t fl = decode_rdd18_dist_mm_x100(rd_be16(vp));
                        if (fl > 0U) { info.focal_length_x100 = fl; got_any = true; }
                    } else if (tag == 0x8100U && ilen == 16U && !info.has_ext_meta) {
                        info.ae_mode = vp[13];
                    } else if (tag == 0x8106U && ilen == 8U) {
                        rtmd_fps_num = rd_be32(vp + 0U);
                        rtmd_fps_den = rd_be32(vp + 4U);
                    } else if (tag == 0x8108U && ilen == 4U && !info.has_ext_meta) {
                        uint32_t wbk = rd_be32(vp);
                        if (wbk >= 1800U && wbk <= 15000U) {
                            info.wb_kelvin   = wbk;
                            info.color_hint |= (1U << 3); // Exact hardware camera WB Kelvin
                            got_any          = true;
                        }
                    } else if (tag == 0x8109U && ilen == 8U && !info.has_ext_meta) {
                        uint32_t sn = rd_be32(vp + 0U);
                        uint32_t sd = rd_be32(vp + 4U);
                        if (sn > 0U && sd > 0U) {
                            info.shutter_num = sn;
                            info.shutter_den = sd;
                            got_any          = true;
                        }
                    } else if (tag == 0x810dU && ilen == 1U && !info.has_ext_meta) {
                        info.wb_mode = vp[0];
                    } else if (tag == 0x8114U && ilen >= 12U && info.camera_serial[0] == '\0') {
                        size_t sp = 0U;
                        while (sp < ilen && vp[sp] != 0U && vp[sp] != ' ') ++sp;
                        while (sp < ilen && vp[sp] == ' ') ++sp;
                        size_t w = 0U;
                        while (sp + w < ilen && vp[sp + w] >= 33U && vp[sp + w] < 127U && w + 1U < sizeof(info.camera_serial)) {
                            info.camera_serial[w] = static_cast<char>(vp[sp + w]);
                            ++w;
                        }
                        info.camera_serial[w] = '\0';
                    } else if (tag == 0x8115U && ilen == 2U && !info.has_ext_meta) {
                        uint32_t v_iso = rd_be16(vp);
                        if (v_iso >= 40U && v_iso <= 512000U) { info.iso = v_iso; got_any = true; }
                    } else if (tag == 0x8119U && ilen == 4U && info.exposure_index == 0U) {
                        uint32_t v_ei = rd_be32(vp);
                        if (v_ei >= 40U && v_ei <= 512000U) { info.exposure_index = v_ei; got_any = true; }
                    } else if (tag == 0x811eU && ilen == 4U && info.base_iso == 0U) {
                        uint32_t v_base = rd_be32(vp);
                        if (v_base >= 40U && v_base <= 512000U) { info.base_iso = v_base; got_any = true; }
                    } else if (tag == 0xe503U && ilen == 1U && info.ibis_mode == 0xFFU) {
                        info.ibis_mode = vp[0];
                        got_any = true;
                    } else if (tag == 0xe54dU && ilen == 2U && info.isp_wb_r_q12 == 0U) {
                        info.isp_wb_r_q12 = rd_be16(vp);
                    } else if (tag == 0xe54eU && ilen == 2U) {
                        b_fallback_q12 = rd_be16(vp);
                    } else if (tag == 0xe54fU && ilen == 2U && info.isp_wb_g_q12 == 0U) {
                        info.isp_wb_g_q12 = rd_be16(vp);
                    } else if (tag == 0xe550U && ilen == 2U && info.isp_wb_b_q12 == 0U) {
                        info.isp_wb_b_q12 = rd_be16(vp);
                    }
                    cur += 4U + ilen;
                }
            }
            if (kend <= off) break;
            off = kend;
        }
        if (info.isp_wb_b_q12 == 0U && b_fallback_q12 != 0U) {
            info.isp_wb_b_q12 = b_fallback_q12;
        }
        break;
    }

    if (xml_ltc_bcd != 0U && !info.has_ext_meta) {
        double sraw_fps = static_cast<double>(info.fps_num) / std::max(1U, info.fps_den);
        double mp4_fps  = (rtmd_fps_den > 0U) ? (static_cast<double>(rtmd_fps_num) / rtmd_fps_den) : sraw_fps;
        if (info.tc_packed == 0U || std::fabs(sraw_fps - mp4_fps) < 0.15) {
            info.tc_packed = xml_ltc_bcd;
        }
    }
    if (got_any) {
        info.has_ext_meta        = true;
        info.from_companion_rtmd = true;
        if (info.base_iso == 0U) {
            info.base_iso = ClipInfo::infer_dual_base_iso(info.iso, info.is_slog3_clip(), info.log_mode);
        }
        if (info.exposure_index == 0U) info.exposure_index = info.iso;
    }
}

static inline bool parse_sraw_clip(int fd, const std::string &sraw_path, ClipInfo &info) {
    info = ClipInfo{};
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(kMinHeaderBytes)) {
        return false;
    }
    info.file_size = static_cast<uint64_t>(st.st_size);

    uint8_t hdr[kDefaultHeaderBytes] = {0};
    size_t hdr_probe = static_cast<size_t>(std::min<uint64_t>(info.file_size, sizeof(hdr)));
    if (!pread_exact(fd, hdr, hdr_probe, 0)) return false;

    if (!is_valid_sraw_magic(hdr)) return false;
    std::memcpy(info.magic, hdr, 8);
    info.magic[8] = '\0';

    info.version = rd_u32(hdr + 8);
    if (info.version != 3U) return false;

    info.mode_key       = rd_u32(hdr + 12);
    info.width          = rd_u32(hdr + 16);
    info.height         = rd_u32(hdr + 20);
    info.active_w       = rd_u32(hdr + 24);
    info.active_h       = rd_u32(hdr + 28);
    info.frame_bytes    = rd_u64(hdr + 32);
    info.num_frames_hdr = rd_u64(hdr + 40);
    info.raw_fmt        = rd_u32(hdr + 48);
    info.fps_num        = rd_u32(hdr + 52);
    info.fps_den        = rd_u32(hdr + 56);
    info.vfc_us         = rd_u32(hdr + 60);
    info.header_size    = rd_u32(hdr + 64);
    info.frame_hdr_size = rd_u32(hdr + 68);
    info.cfa            = rd_u32(hdr + 72);
    info.black_level    = rd_u32(hdr + 76);
    info.white_level    = rd_u32(hdr + 80);
    info.bit_depth      = rd_u32(hdr + 84);
    info.color_hint     = rd_u32(hdr + 88);
    info.sync_adjust_frames = rd_i32(hdr + 96);
    info.tc_packed      = rd_u32(hdr + 100);
    info.bext_time_ref  = rd_u64(hdr + 104);
    info.audio_sr       = rd_u32(hdr + 112);
    info.audio_ch       = rd_u16(hdr + 116);
    info.audio_bits     = rd_u16(hdr + 118);
    info.wb_kelvin      = rd_u32(hdr + 124);

    std::memcpy(info.reel_name, hdr + 176, 32);
    info.reel_name[32] = '\0';
    std::memcpy(info.wav_name, hdr + 208, 32);
    info.wav_name[32] = '\0';
    std::memcpy(info.datetime_str, hdr + 240, 24);
    info.datetime_str[24] = '\0';
    info.index_off           = rd_u64(hdr + 264);
    info.aud_index_off       = rd_u64(hdr + 272);
    info.aud_total_pcm_bytes = rd_u64(hdr + 280);
    info.aud_trim_lead_bytes = rd_u32(hdr + 288);
    if (hdr_probe >= 360U) {
        info.iso                = rd_u32(hdr + 340);
        info.shutter_num        = rd_u32(hdr + 344);
        info.shutter_den        = rd_u32(hdr + 348);
        info.log_mode           = rd_u32(hdr + 352);
        info.shutter_angle_mdeg = rd_u32(hdr + 356);
    }
    (void)parse_sraw_ext1_block(hdr, hdr_probe, info);

    if (info.width == 0 || info.width > 16384U || info.height == 0 || info.height > 16384U ||
        (info.width & 1U) != 0 || (info.height & 1U) != 0) {
        return false;
    }
    if (info.active_w == 0 || info.active_w > info.width) info.active_w = info.width;
    if (info.active_h == 0 || info.active_h > info.height) info.active_h = info.height;
    info.active_w &= ~1U;
    info.active_h &= ~1U;

    if (info.raw_fmt == 0U) {
        uint8_t p4[4] = {0};
        uint64_t p0_off = static_cast<uint64_t>(info.header_size ? info.header_size : kDefaultHeaderBytes) +
                          static_cast<uint64_t>(info.frame_hdr_size ? info.frame_hdr_size : kDefaultFrameHdrBytes);
        uint64_t lt4_bytes = static_cast<uint64_t>(info.width / 64U) * (info.height / 2U) * 60ULL;
        uint64_t lt5_bytes = static_cast<uint64_t>(info.width / 64U) * (info.height / 2U) * 64ULL;
        if (p0_off + 4ULL <= info.file_size && pread_exact(fd, p4, 4, p0_off) && rd_u32(p4) == kRdc7Magic) info.raw_fmt = 7U;
        else if (info.frame_bytes >= static_cast<uint64_t>(info.width) * info.height * 2ULL) info.raw_fmt = 16U;
        else if (info.frame_bytes == lt4_bytes) info.raw_fmt = 4U;
        else if (info.frame_bytes == lt5_bytes) info.raw_fmt = 5U;
        else info.raw_fmt = 6U;
    }
    if (info.raw_fmt != 4U && info.raw_fmt != 5U && info.raw_fmt != 6U && info.raw_fmt != 7U &&
        (info.raw_fmt < 13U || info.raw_fmt > 16U)) {
        return false;
    }
    if ((info.raw_fmt >= 4U && info.raw_fmt <= 7U) && (info.width % 64U) != 0U) {
        return false;
    }
    if (info.fps_num == 0 || info.fps_den == 0) {
        info.fps_num = 24000U;
        info.fps_den = 1001U;
    }
    if (info.header_size < kMinHeaderBytes || info.header_size > kMaxHeaderBytes) {
        info.header_size = kDefaultHeaderBytes;
    }
    if (info.frame_hdr_size < 64U || info.frame_hdr_size > kMaxHeaderBytes) {
        info.frame_hdr_size = kDefaultFrameHdrBytes;
    }
    if (info.black_level == 0U) info.black_level = 512U;
    if (info.white_level <= info.black_level) info.white_level = 65535U;
    if (info.bit_depth == 0U) info.bit_depth = (info.raw_fmt >= 4U && info.raw_fmt <= 7U) ? 12U : 16U;
    if (info.wb_kelvin < 1800U || info.wb_kelvin > 15000U) info.wb_kelvin = 5500U;
    if (info.iso == 0U) info.iso = ((info.color_hint & 4U) != 0U) ? 800U : 640U;
    if (info.shutter_num == 0U || info.shutter_den == 0U) {
        info.shutter_num = 1U;
        info.shutter_den = std::max(1U, ((info.fps_num + info.fps_den / 2U) / std::max(1U, info.fps_den)) * 2U);
    }

    // 1. Try O(1) A7M4INDX / A7S3INDX footer index with FNV-1a 64-bit verification
    bool index_ok = false;
    if (info.index_off >= info.header_size && info.index_off + 32ULL <= info.file_size) {
        uint8_t ihdr[32];
        if (pread_exact(fd, ihdr, 32, info.index_off) && is_valid_indx_magic(ihdr)) {
            uint32_t iver        = rd_u32(ihdr + 8);
            uint32_t count       = rd_u32(ihdr + 12);
            uint32_t ent_sz      = rd_u32(ihdr + 16);
            uint32_t tail_gbytes = rd_u32(ihdr + 20);
            uint64_t stored_crc  = rd_u64(ihdr + 24);
            uint64_t blob_bytes  = static_cast<uint64_t>(count) * 16ULL + tail_gbytes;
            if (iver == 1U && ent_sz == 16U && count > 0U && count <= 2000000U &&
                info.index_off + 32ULL + blob_bytes <= info.file_size) {
                std::vector<uint8_t> blob(static_cast<size_t>(blob_bytes));
                if (pread_exact(fd, blob.data(), blob.size(), info.index_off + 32ULL) &&
                    fnv1a_64(blob.data(), blob.size()) == stored_crc) {
                    info.frames.resize(count);
                    bool bounds_ok = true;
                    for (uint32_t i = 0; i < count; ++i) {
                        const uint8_t *ep = blob.data() + static_cast<size_t>(i) * 16U;
                        FrameEntry fe;
                        fe.file_offset = rd_u64(ep + 0);
                        fe.payload_len = rd_u32(ep + 8);
                        fe.gyro_bytes  = rd_u16(ep + 12);
                        fe.gyro_slots  = ep[14];
                        fe.flags       = ep[15];
                        if (fe.file_offset < info.header_size ||
                            fe.payload_len == 0U || fe.payload_len > (128U << 20) ||
                            fe.file_offset + info.frame_hdr_size + fe.payload_len + fe.gyro_bytes > info.file_size) {
                            bounds_ok = false;
                            break;
                        }
                        info.frames[i] = fe;
                    }
                    index_ok = bounds_ok;
                }
            }
        }
    }

    // 1b. Optional O(1) A7S3AUDX embedded unlimited audio index
    bool aud_index_ok = false;
    if (info.aud_index_off >= info.header_size && info.aud_index_off + 32ULL <= info.file_size) {
        uint8_t ahdr[32];
        if (pread_exact(fd, ahdr, 32, info.aud_index_off) && std::memcmp(ahdr, "A7S3AUDX", 8) == 0) {
            uint32_t aver       = rd_u32(ahdr + 8);
            uint32_t acount     = rd_u32(ahdr + 12);
            uint32_t aent_sz    = rd_u32(ahdr + 16);
            uint32_t trim_bytes = rd_u32(ahdr + 20);
            uint64_t acrc       = rd_u64(ahdr + 24);
            uint64_t ablob_sz   = static_cast<uint64_t>(acount) * 16ULL;
            if (aver == 1U && aent_sz == 16U && acount > 0U && acount <= 4000000U &&
                info.aud_index_off + 32ULL + ablob_sz <= info.file_size) {
                std::vector<uint8_t> ablob(static_cast<size_t>(ablob_sz));
                if (pread_exact(fd, ablob.data(), ablob.size(), info.aud_index_off + 32ULL) &&
                    fnv1a_64(ablob.data(), ablob.size()) == acrc) {
                    uint16_t blk = static_cast<uint16_t>((info.audio_ch ? info.audio_ch : 2U) * ((info.audio_bits ? info.audio_bits : 16U) / 8U));
                    if (blk == 0) blk = 4U;
                    info.aud_chunks.clear();
                    info.aud_chunks.reserve(acount);
                    uint64_t cum_frames = 0;
                    bool abounds_ok = true;
                    for (uint32_t i = 0; i < acount; ++i) {
                        const uint8_t *ep = ablob.data() + static_cast<size_t>(i) * 16U;
                        uint64_t poff = rd_u64(ep + 0);
                        uint32_t plen = rd_u32(ep + 8) & ~static_cast<uint32_t>(blk - 1U);
                        if (poff < info.header_size || plen == 0U || plen > (64U << 20) || poff + plen > info.file_size) {
                            abounds_ok = false;
                            break;
                        }
                        AudioChunkEntry ace;
                        ace.pcm_file_offset = poff;
                        ace.pcm_bytes       = plen;
                        ace.raw_start_frame = cum_frames;
                        cum_frames += plen / blk;
                        info.aud_chunks.push_back(ace);
                    }
                    if (abounds_ok && cum_frames > 0) {
                        info.aud_raw_frames = cum_frames;
                        info.aud_trim_lead_bytes = trim_bytes;
                        uint64_t trim_f = trim_bytes / blk;
                        uint64_t avail_f = (cum_frames > trim_f) ? (cum_frames - trim_f) : 0ULL;
                        if (info.aud_total_pcm_bytes >= blk) {
                            uint64_t hdr_f = info.aud_total_pcm_bytes / blk;
                            info.aud_synced_frames = std::min<uint64_t>(avail_f, hdr_f);
                        } else {
                            info.aud_synced_frames = avail_f;
                        }
                        if (info.audio_sr == 0) info.audio_sr = 48000U;
                        if (info.audio_ch == 0) info.audio_ch = 2U;
                        if (info.audio_bits == 0) info.audio_bits = 16U;
                        aud_index_ok = (info.aud_synced_frames > 0);
                    } else {
                        info.aud_chunks.clear();
                    }
                }
            }
        }
    }
    (void)aud_index_ok;

    // 2. Mandatory sequential FRM3 + AUD3 scan fallback for unclosed / power-loss clips
    if (!index_ok) {
        info.frames.clear();
        info.aud_chunks.clear();
        uint16_t blk = static_cast<uint16_t>((info.audio_ch ? info.audio_ch : 2U) * ((info.audio_bits ? info.audio_bits : 16U) / 8U));
        if (blk == 0) blk = 4U;
        uint64_t cum_aud_frames = 0;
        uint64_t off = info.header_size;
        uint8_t fhdr[16];
        while (off + info.frame_hdr_size <= info.file_size) {
            if (!pread_exact(fd, fhdr, 16, off)) break;
            uint32_t magic = rd_u32(fhdr + 0);
            if (magic == kFrameMagicFRM3) {
                FrameEntry fe;
                fe.file_offset = off;
                fe.payload_len = rd_u32(fhdr + 8);
                fe.gyro_bytes  = rd_u16(fhdr + 12);
                fe.gyro_slots  = fhdr[14];
                fe.flags       = fhdr[15];
                uint64_t step = static_cast<uint64_t>(info.frame_hdr_size) + fe.payload_len + fe.gyro_bytes;
                if (fe.payload_len == 0U || fe.payload_len > (128U << 20) || off + step > info.file_size) {
                    break;
                }
                info.frames.push_back(fe);
                off += step;
            } else if (magic == kChunkMagicAUD3) {
                uint32_t pcm_len = rd_u32(fhdr + 8);
                uint16_t pad_len = rd_u16(fhdr + 12);
                uint64_t step = static_cast<uint64_t>(info.frame_hdr_size) + pcm_len + pad_len;
                if (pcm_len == 0U || pcm_len > (64U << 20) || off + step > info.file_size) {
                    break;
                }
                uint32_t clean_pcm = pcm_len & ~static_cast<uint32_t>(blk - 1U);
                if (clean_pcm > 0U) {
                    AudioChunkEntry ace;
                    ace.pcm_file_offset = off + info.frame_hdr_size;
                    ace.pcm_bytes       = clean_pcm;
                    ace.raw_start_frame = cum_aud_frames;
                    cum_aud_frames += clean_pcm / blk;
                    info.aud_chunks.push_back(ace);
                }
                off += step;
            } else {
                break;
            }
        }
        if (cum_aud_frames > 0 && !info.frames.empty()) {
            info.aud_raw_frames    = cum_aud_frames;
            info.aud_synced_frames = cum_aud_frames;
            if (info.audio_sr == 0) info.audio_sr = 48000U;
            if (info.audio_ch == 0) info.audio_ch = 2U;
            if (info.audio_bits == 0) info.audio_bits = 16U;
        }
    }

    if (info.frames.empty()) return false;

    info.total_gyro_samples = 0ULL;
    for (const auto &fe : info.frames) {
        info.total_gyro_samples += fe.gyro_bytes / sizeof(ImuSample);
    }

    // 3. Locate companion Broadcast .WAV or simultaneously recorded Sony XAVC .MP4 in same directory
    if (!sraw_path.empty()) {
        std::string dir;
        std::string stem = sraw_path;
        auto slash = sraw_path.find_last_of("/\\");
        if (slash != std::string::npos) {
            dir = sraw_path.substr(0, slash + 1);
            stem = sraw_path.substr(slash + 1);
        }
        auto dot = stem.find_last_of('.');
        if (dot != std::string::npos) stem = stem.substr(0, dot);

        std::vector<std::string> wav_candidates;
        std::string clean_hdr_wav = sanitize_companion_name(info.wav_name);
        if (!clean_hdr_wav.empty()) wav_candidates.push_back(dir + clean_hdr_wav);
        wav_candidates.push_back(dir + stem + ".WAV");
        wav_candidates.push_back(dir + stem + ".wav");
        for (const auto &cand : wav_candidates) {
            if (parse_wav_file(cand, info.wav)) break;
        }

        if (!info.has_embedded_audio() && !info.wav.valid) {
            std::vector<std::string> mp4_candidates;
            if (!clean_hdr_wav.empty()) mp4_candidates.push_back(dir + clean_hdr_wav);
            mp4_candidates.push_back(dir + stem + ".MP4");
            mp4_candidates.push_back(dir + stem + ".mp4");
            for (const auto &cand : mp4_candidates) {
                if (parse_mp4_pcm_audio(cand, info.mp4_aud)) break;
            }
        }

        // Enrich older pre-v1.5.0 .SRAW clips (or clips without embedded lens/RTMD block) from companion M01.XML + .MP4 RTMD
        if (!info.has_ext_meta ||
            (info.lens_model[0] == '\0' && info.f_number_x100 == 0U && info.focal_length_x100 == 0U)) {
            enrich_clip_info_from_companion_sony_media(dir, stem, info);
        }
    }

    // 4. Always bake native Sony IMX510 Dual Base ISO (640/12800 Normal, 800/12800 Cine EI, 800/16000 Flex S-Log3)
    //    even on legacy pre-v1.5.0 clips or standalone takes without companion RTMD.
    if (info.base_iso == 0U) {
        info.base_iso = ClipInfo::infer_dual_base_iso(info.iso, info.is_slog3_clip(), info.log_mode);
    }
    if (info.exposure_index == 0U) {
        info.exposure_index = info.iso;
    }

    // 5. For Sony CAMLV clips shot in camera AWB (wb_kelvin == 5500 default without explicit-WB bit 3),
    //    compute a 100% clip-constant Planckian Auto-WB once at clip open (zero frame-to-frame WB drift).
    if ((info.color_hint & 1U) != 0U && (info.color_hint & 8U) == 0U && info.wb_kelvin == 5500U) {
        info.wb_kelvin = estimate_camlv_clip_awb_kelvin(fd, info);
    }

    info.valid = true;
    return true;
}

// ---------- Sony BIONZ XR RDC6 (12-bit Hardware Block-Compressed Bayer) Tables & Decoder ----------

struct RdcTables {
    uint16_t inv_compand_u16[32769];
    uint8_t  imin_gather[32][32];

    RdcTables() {
        for (int im = 0; im < 32; ++im) {
            for (int k = 0; k < 32; ++k) {
                imin_gather[im][k] = static_cast<uint8_t>((k < im) ? k : ((k == im) ? 31 : (k - 1)));
            }
        }
        for (int i = 0; i <= 32768; ++i) {
            float x = static_cast<float>(i) * 0.5f;
            float y = 0.0f;
            if (x < 4096.0f)       y = x * 0.25f;
            else if (x < 6144.0f)  y = 1024.0f + (x - 4096.0f) * 0.5f;
            else if (x < 8192.0f)  y = 2048.0f + (x - 6144.0f) * 1.0f;
            else if (x < 10240.0f) y = 4096.0f + (x - 8192.0f) * 2.0f;
            else if (x < 12288.0f) y = 8192.0f + (x - 10240.0f) * 4.0f;
            else if (x < 14336.0f) y = 16384.0f + (x - 12288.0f) * 8.0f;
            else                   y = 32768.0f + (x - 14336.0f) * 16.0f;
            int iv = static_cast<int>(std::lround(y));
            if (iv < 0) iv = 0;
            if (iv > 65535) iv = 65535;
            inv_compand_u16[i] = static_cast<uint16_t>(iv);
        }
    }
};

static inline const RdcTables &rdc_tables() {
    static const RdcTables kTbl;
    return kTbl;
}

static constexpr int32_t kScale14X2[16] = {
    2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384
};

static constexpr uint8_t kIdxB[31] = {
    4, 15, 14, 13, 12, 23, 22, 21, 20, 31, 30, 29, 28, 39, 38, 37,
    36, 47, 46, 45, 44, 55, 54, 53, 52, 63, 62, 61, 60, 59, 58
};

static constexpr uint8_t kIdxA[26] = {
    11, 10, 9, 8, 19, 18, 17, 16, 27, 26, 25, 24, 35, 34, 33, 32,
    43, 42, 41, 40, 51, 50, 49, 48, 57, 56
};

// Decode one 64-byte RDC6 half-tile into 32 interleaved (A, B) or (B, A) 16-bit linear Bayer pixels
static inline void decode_rdc6_half64(
    const uint8_t half[64],
    uint16_t *dst_row64,
    bool swap_ab,
    const RdcTables &tbl)
{
    uint64_t w0 = rd_u64(half);

    // Channel B (Green, 8-bit deltas)
    uint32_t b_step   = static_cast<uint32_t>((w0 >> 59) & 0xFU);
    int32_t  b_b14_x2 = static_cast<int32_t>(((w0 >> 45) & 0x3FFFU) << 1);
    uint32_t b_imin   = static_cast<uint32_t>((w0 >> 40) & 31U);
    int32_t  b_scale  = kScale14X2[b_step];

    uint8_t vb32[32];
    for (int i = 0; i < 31; ++i) vb32[i] = half[kIdxB[i]];
    vb32[31] = 0;

    // Channel A (Red/Blue, 7-bit deltas packed across 28 bytes)
    uint32_t a_step   = static_cast<uint32_t>((w0 >> 28) & 0xFU);
    int32_t  a_b14_x2 = static_cast<int32_t>(((w0 >> 14) & 0x3FFFU) << 1);
    uint32_t a_imin   = static_cast<uint32_t>((w0 >> 9) & 31U);
    int32_t  a_scale  = kScale14X2[a_step];

    uint8_t buf29[29];
    buf29[0] = static_cast<uint8_t>(half[1] & 1U);
    buf29[1] = half[0];
    for (int i = 0; i < 26; ++i) buf29[2 + i] = half[kIdxA[i]];
    buf29[28] = 0;

    uint8_t va32[32];
    for (int g = 0; g < 4; ++g) {
        const uint8_t *gp = buf29 + g * 7;
        uint8_t *vp = va32 + g * 8;
        vp[0] = static_cast<uint8_t>(((gp[0] << 6) | (gp[1] >> 2)) & 0x7FU);
        vp[1] = static_cast<uint8_t>(((gp[1] << 5) | (gp[2] >> 3)) & 0x7FU);
        vp[2] = static_cast<uint8_t>(((gp[2] << 4) | (gp[3] >> 4)) & 0x7FU);
        vp[3] = static_cast<uint8_t>(((gp[3] << 3) | (gp[4] >> 5)) & 0x7FU);
        vp[4] = static_cast<uint8_t>(((gp[4] << 2) | (gp[5] >> 6)) & 0x7FU);
        vp[5] = static_cast<uint8_t>(((gp[5] << 1) | (gp[6] >> 7)) & 0x7FU);
        vp[6] = static_cast<uint8_t>(gp[6] & 0x7FU);
        vp[7] = static_cast<uint8_t>((gp[7] >> 1) & 0x7FU);
    }
    va32[31] = 0;

    const uint8_t *ga = tbl.imin_gather[a_imin];
    const uint8_t *gb = tbl.imin_gather[b_imin];

    if (!swap_ab) {
        // Even row (2y): [R, Gr, R, Gr, ...] = [A, B]
        for (int k = 0; k < 32; ++k) {
            int32_t ax2 = a_b14_x2 + static_cast<int32_t>(va32[ga[k]]) * a_scale;
            int32_t bx2 = b_b14_x2 + static_cast<int32_t>(vb32[gb[k]]) * b_scale;
            if (ax2 < 0) ax2 = 0; else if (ax2 > 32768) ax2 = 32768;
            if (bx2 < 0) bx2 = 0; else if (bx2 > 32768) bx2 = 32768;
            dst_row64[k * 2 + 0] = tbl.inv_compand_u16[ax2];
            dst_row64[k * 2 + 1] = tbl.inv_compand_u16[bx2];
        }
    } else {
        // Odd row (2y+1): [Gb, B, Gb, B, ...] = [B, A]
        for (int k = 0; k < 32; ++k) {
            int32_t bx2 = b_b14_x2 + static_cast<int32_t>(vb32[gb[k]]) * b_scale;
            int32_t ax2 = a_b14_x2 + static_cast<int32_t>(va32[ga[k]]) * a_scale;
            if (bx2 < 0) bx2 = 0; else if (bx2 > 32768) bx2 = 32768;
            if (ax2 < 0) ax2 = 0; else if (ax2 > 32768) ax2 = 32768;
            dst_row64[k * 2 + 0] = tbl.inv_compand_u16[bx2];
            dst_row64[k * 2 + 1] = tbl.inv_compand_u16[ax2];
        }
    }
}

// Forward compand 16-bit linear (0..65535) -> 14-bit BIONZ XR b14 (0..16383) for RDC6 encoder / test tools
static inline uint16_t fwd_compand_b14(uint16_t lin) {
    float y = static_cast<float>(lin);
    float x = 0.0f;
    if (y < 1024.0f)       x = y * 4.0f;
    else if (y < 2048.0f)  x = 4096.0f + (y - 1024.0f) * 2.0f;
    else if (y < 4096.0f)  x = 6144.0f + (y - 2048.0f) * 1.0f;
    else if (y < 8192.0f)  x = 8192.0f + (y - 4096.0f) * 0.5f;
    else if (y < 16384.0f) x = 10240.0f + (y - 8192.0f) * 0.25f;
    else if (y < 32768.0f) x = 12288.0f + (y - 16384.0f) * 0.125f;
    else                   x = 14336.0f + (y - 32768.0f) * 0.0625f;
    int iv = static_cast<int>(std::lround(x));
    if (iv < 0) iv = 0;
    if (iv > 16383) iv = 16383;
    return static_cast<uint16_t>(iv);
}

// Encode a contiguous 16-bit RGGB Bayer frame (width % 64 == 0, height % 2 == 0) into Sony RDC6 (1 byte/px)
static inline void encode_rdc6_frame(const uint16_t *bayer_u16, uint32_t width, uint32_t height, uint8_t *out_rdc) {
    uint32_t rows_half = height / 2U;
    uint32_t cols_tile = width / 64U;

    auto encode_half = [](const uint16_t *row64, bool swap_ab, uint8_t half[64]) {
        std::memset(half, 0, 64);
        int32_t a_b14[32], b_b14[32];
        for (int k = 0; k < 32; ++k) {
            uint16_t p0 = row64[k * 2 + 0];
            uint16_t p1 = row64[k * 2 + 1];
            a_b14[k] = fwd_compand_b14(swap_ab ? p1 : p0);
            b_b14[k] = fwd_compand_b14(swap_ab ? p0 : p1);
        }
        int a_imin = 0, b_imin = 0;
        for (int k = 1; k < 32; ++k) {
            if (a_b14[k] < a_b14[a_imin]) a_imin = k;
            if (b_b14[k] < b_b14[b_imin]) b_imin = k;
        }
        int32_t a_min = a_b14[a_imin], a_max_d = 0;
        int32_t b_min = b_b14[b_imin], b_max_d = 0;
        for (int k = 0; k < 32; ++k) {
            a_max_d = std::max(a_max_d, (a_b14[k] - a_min) * 2);
            b_max_d = std::max(b_max_d, (b_b14[k] - b_min) * 2);
        }
        uint32_t a_step = 15, b_step = 15;
        for (uint32_t s = 0; s < 16; ++s) {
            if (127 * kScale14X2[s] >= a_max_d) { a_step = s; break; }
        }
        for (uint32_t s = 0; s < 16; ++s) {
            if (255 * kScale14X2[s] >= b_max_d) { b_step = s; break; }
        }

        uint8_t vb31[31] = {0};
        int out_b = 0;
        for (int k = 0; k < 32; ++k) {
            if (k == b_imin) continue;
            int32_t d = ((b_b14[k] - b_min) * 2 + kScale14X2[b_step] / 2) / kScale14X2[b_step];
            if (d < 0) d = 0; else if (d > 255) d = 255;
            vb31[out_b++] = static_cast<uint8_t>(d);
        }

        uint8_t va32[32] = {0};
        int out_a = 0;
        for (int k = 0; k < 32; ++k) {
            if (k == a_imin) continue;
            int32_t d = ((a_b14[k] - a_min) * 2 + kScale14X2[a_step] / 2) / kScale14X2[a_step];
            if (d < 0) d = 0; else if (d > 127) d = 127;
            va32[out_a++] = static_cast<uint8_t>(d);
        }
        va32[31] = 0;

        uint8_t buf29[29] = {0};
        // Pack four 8-value 7-bit groups (inverse of decoder lines 196..203)
        // Note: vp[7] of group g overlaps bit[7:1] of gp[7] which is gp[0] of group g+1!
        // Specifically: decoder reads g[g, 0..7] at stride 7:
        //   vp[0] = ((gp[0]<<6) | (gp[1]>>2)) & 0x7F  -> gp[0] bit0 = vp[0] bit6; gp[1] bits[7:2] = vp[0] bits[5:0]
        //   vp[1] = ((gp[1]<<5) | (gp[2]>>3)) & 0x7F  -> gp[1] bits[1:0] = vp[1] bits[6:5]; gp[2] bits[7:3] = vp[1] bits[4:0]
        //   ...
        //   vp[6] = gp[6] & 0x7F                      -> gp[6] bits[6:0] = vp[6] bits[6:0]
        //   vp[7] = (gp[7] >> 1) & 0x7F               -> gp[7] bits[7:1] = vp[7] bits[6:0] (and gp[7] bit0 = next group's vp[0] bit6!)
        for (int g = 3; g >= 0; --g) {
            const uint8_t *vp = va32 + g * 8;
            uint8_t *gp = buf29 + g * 7;
            gp[0] = static_cast<uint8_t>((gp[0] & 0xFEU) | ((vp[0] >> 6) & 0x01U));
            gp[1] = static_cast<uint8_t>(((vp[0] & 0x3FU) << 2) | ((vp[1] >> 5) & 0x03U));
            gp[2] = static_cast<uint8_t>(((vp[1] & 0x1FU) << 3) | ((vp[2] >> 4) & 0x07U));
            gp[3] = static_cast<uint8_t>(((vp[2] & 0x0FU) << 4) | ((vp[3] >> 3) & 0x0FU));
            gp[4] = static_cast<uint8_t>(((vp[3] & 0x07U) << 5) | ((vp[4] >> 2) & 0x1FU));
            gp[5] = static_cast<uint8_t>(((vp[4] & 0x03U) << 6) | ((vp[5] >> 1) & 0x3FU));
            gp[6] = static_cast<uint8_t>(((vp[5] & 0x01U) << 7) | (vp[6] & 0x7FU));
            gp[7] = static_cast<uint8_t>((gp[7] & 0x01U) | ((vp[7] & 0x7FU) << 1));
        }

        uint64_t w0 = 0;
        w0 |= (static_cast<uint64_t>(b_step & 0xFU) << 59);
        w0 |= (static_cast<uint64_t>(b_min & 0x3FFFU) << 45);
        w0 |= (static_cast<uint64_t>(b_imin & 31U) << 40);
        w0 |= (static_cast<uint64_t>(a_step & 0xFU) << 28);
        w0 |= (static_cast<uint64_t>(a_min & 0x3FFFU) << 14);
        w0 |= (static_cast<uint64_t>(a_imin & 31U) << 9);
        w0 |= (static_cast<uint64_t>(buf29[0] & 1U) << 8);
        w0 |= static_cast<uint64_t>(buf29[1]);
        wr_u64(half, w0);

        for (int i = 0; i < 31; ++i) half[kIdxB[i]] = vb31[i];
        for (int i = 0; i < 26; ++i) half[kIdxA[i]] = buf29[2 + i];
    };

    for (uint32_t rh = 0; rh < rows_half; ++rh) {
        const uint16_t *r0 = bayer_u16 + (rh * 2U + 0U) * width;
        const uint16_t *r1 = bayer_u16 + (rh * 2U + 1U) * width;
        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            uint8_t h0[64], h1[64];
            encode_half(r0 + ct * 64U, false, h0);
            encode_half(r1 + ct * 64U, true,  h1);
            // Interleave (2, 8, 8) -> (8, 2, 8) matching Sony hardware RDC6 DMA layout
            uint8_t *tile_dst = out_rdc + (rh * cols_tile + ct) * 128U;
            for (int blk = 0; blk < 8; ++blk) {
                std::memcpy(tile_dst + blk * 16 + 0, h0 + blk * 8, 8);
                std::memcpy(tile_dst + blk * 16 + 8, h1 + blk * 8, 8);
            }
        }
    }
}

// Decode one 30-byte RDC4 (SRAW LT, 60 B / 64x2 tile, full 4-bit Green 70.6 dB + 2-bit R/B, ~63 dB S-Log3 PSNR) half-tile
static inline void decode_rdc4_lt_half30(
    const uint8_t in30[30],
    uint16_t *dst_row64,
    bool swap_ab,
    const RdcTables &tbl)
{
    static constexpr uint8_t kLut4_255[16] = {
        0, 18, 33, 48, 65, 81, 96, 112, 129, 145, 160, 176, 193, 209, 224, 240
    };
    static constexpr uint8_t kLut2_127[4] = { 16, 47, 75, 104 };
    static constexpr uint8_t kLut1_127[4] = { 32, 32, 82,  82 };

    uint32_t b_hdr = static_cast<uint32_t>(in30[0]) |
                     (static_cast<uint32_t>(in30[1]) << 8) |
                     (static_cast<uint32_t>(in30[2]) << 16);
    uint32_t b_imin   = b_hdr & 31U;
    int32_t  b_b14_x2 = static_cast<int32_t>(((b_hdr >> 5) & 0x3FFFU) << 1);
    uint32_t b_step   = (b_hdr >> 19) & 0xFU;
    int32_t  b_scale  = kScale14X2[b_step];

    uint32_t a_hdr = static_cast<uint32_t>(in30[3]) |
                     (static_cast<uint32_t>(in30[4]) << 8) |
                     (static_cast<uint32_t>(in30[5]) << 16);
    uint32_t a_imin   = (a_hdr >> 1) & 31U;
    int32_t  a_b14_x2 = static_cast<int32_t>(((a_hdr >> 6) & 0x3FFFU) << 1);
    uint32_t a_step   = (a_hdr >> 20) & 0xFU;
    int32_t  a_scale  = kScale14X2[a_step];

    uint8_t vb32[32];
    for (int i = 0; i < 16; ++i) {
        uint8_t b = in30[6 + i];
        vb32[i * 2 + 0] = kLut4_255[b & 0xFU];
        if (i * 2 + 1 < 31) vb32[i * 2 + 1] = kLut4_255[b >> 4];
    }
    vb32[31] = 0U;

    uint8_t va32[32];
    for (int i = 0; i < 8; ++i) {
        uint8_t b = in30[22 + i];
        va32[i * 4 + 0] = ((i & 1) == 0) ? kLut1_127[(b >> 0) & 3U] : kLut2_127[(b >> 0) & 3U];
        va32[i * 4 + 1] = kLut2_127[(b >> 2) & 3U];
        va32[i * 4 + 2] = kLut2_127[(b >> 4) & 3U];
        va32[i * 4 + 3] = kLut2_127[(b >> 6) & 3U];
    }
    va32[31] = 0U;

    const uint8_t *ga = tbl.imin_gather[a_imin];
    const uint8_t *gb = tbl.imin_gather[b_imin];
    if (!swap_ab) {
        for (int k = 0; k < 32; ++k) {
            int32_t ax2 = a_b14_x2 + static_cast<int32_t>(va32[ga[k]]) * a_scale;
            int32_t bx2 = b_b14_x2 + static_cast<int32_t>(vb32[gb[k]]) * b_scale;
            if (ax2 < 0) ax2 = 0; else if (ax2 > 32768) ax2 = 32768;
            if (bx2 < 0) bx2 = 0; else if (bx2 > 32768) bx2 = 32768;
            dst_row64[k * 2 + 0] = tbl.inv_compand_u16[ax2];
            dst_row64[k * 2 + 1] = tbl.inv_compand_u16[bx2];
        }
    } else {
        for (int k = 0; k < 32; ++k) {
            int32_t bx2 = b_b14_x2 + static_cast<int32_t>(vb32[gb[k]]) * b_scale;
            int32_t ax2 = a_b14_x2 + static_cast<int32_t>(va32[ga[k]]) * a_scale;
            if (bx2 < 0) bx2 = 0; else if (bx2 > 32768) bx2 = 32768;
            if (ax2 < 0) ax2 = 0; else if (ax2 > 32768) ax2 = 32768;
            dst_row64[k * 2 + 0] = tbl.inv_compand_u16[bx2];
            dst_row64[k * 2 + 1] = tbl.inv_compand_u16[ax2];
        }
    }
}

// Transcode an RDC6 frame (128 B / 64x2 tile) into RDC4 SRAW-LT (60 B / 64x2 tile, bit-exact with camera NEON)
static inline void transcode_rdc6_to_rdc4_lt(
    const uint8_t *rdc6_src,
    uint32_t width,
    uint32_t height,
    uint8_t *out_lt60)
{
    uint32_t rows_half = height / 2U;
    uint32_t cols_tile = width / 64U;

    auto encode_half = [](const uint8_t half[64], uint8_t out30[30]) {
        out30[0] = half[5]; out30[1] = half[6]; out30[2] = half[7];
        out30[3] = half[1]; out30[4] = half[2]; out30[5] = half[3];

        for (int i = 0; i < 16; ++i) {
            uint32_t v0 = half[kIdxB[i * 2 + 0]];
            uint32_t v1 = (i * 2 + 1 < 31) ? half[kIdxB[i * 2 + 1]] : 0U;
            uint32_t q0 = std::min<uint32_t>(v0 + 8U, 255U) >> 4;
            uint32_t q1 = std::min<uint32_t>(v1 + 8U, 255U) >> 4;
            out30[6 + i] = static_cast<uint8_t>((q0 & 0xFU) | ((q1 & 0xFU) << 4));
        }

        uint8_t buf29[29];
        buf29[0] = static_cast<uint8_t>(half[1] & 1U);
        buf29[1] = half[0];
        for (int i = 0; i < 26; ++i) buf29[2 + i] = half[kIdxA[i]];
        buf29[28] = 0U;

        uint8_t va32[32];
        for (int g = 0; g < 4; ++g) {
            const uint8_t *gp = buf29 + g * 7;
            uint8_t *vp = va32 + g * 8;
            vp[0] = static_cast<uint8_t>(((gp[0] << 6) | (gp[1] >> 2)) & 0x7FU);
            vp[1] = static_cast<uint8_t>(((gp[1] << 5) | (gp[2] >> 3)) & 0x7FU);
            vp[2] = static_cast<uint8_t>(((gp[2] << 4) | (gp[3] >> 4)) & 0x7FU);
            vp[3] = static_cast<uint8_t>(((gp[3] << 3) | (gp[4] >> 5)) & 0x7FU);
            vp[4] = static_cast<uint8_t>(((gp[4] << 2) | (gp[5] >> 6)) & 0x7FU);
            vp[5] = static_cast<uint8_t>(((gp[5] << 1) | (gp[6] >> 7)) & 0x7FU);
            vp[6] = static_cast<uint8_t>(gp[6] & 0x7FU);
            vp[7] = static_cast<uint8_t>((gp[7] >> 1) & 0x7FU);
        }
        va32[31] = 0U;

        uint8_t qa[32];
        for (int g = 0; g < 4; ++g) {
            qa[g * 8 + 0] = static_cast<uint8_t>(((va32[g * 8 + 0] >> 6) & 1U) << 1);
            for (int j = 1; j < 8; ++j) {
                qa[g * 8 + j] = static_cast<uint8_t>((va32[g * 8 + j] >> 5) & 3U);
            }
        }
        qa[31] = 0U;

        for (int m = 0; m < 8; ++m) {
            out30[22 + m] = static_cast<uint8_t>(qa[m * 4 + 0] |
                                                 (qa[m * 4 + 1] << 2) |
                                                 (qa[m * 4 + 2] << 4) |
                                                 (qa[m * 4 + 3] << 6));
        }
    };

    for (uint32_t rh = 0; rh < rows_half; ++rh) {
        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            const uint8_t *tile = rdc6_src + (static_cast<size_t>(rh) * cols_tile + ct) * 128U;
            uint8_t h0[64], h1[64];
            for (int blk = 0; blk < 8; ++blk) {
                std::memcpy(h0 + blk * 8, tile + blk * 16 + 0, 8);
                std::memcpy(h1 + blk * 8, tile + blk * 16 + 8, 8);
            }
            uint8_t *dst60 = out_lt60 + (static_cast<size_t>(rh) * cols_tile + ct) * 60U;
            encode_half(h0, dst60 + 0);
            encode_half(h1, dst60 + 30);
        }
    }
}

// ---------- RDC4 2D Dual-Bucket Bilateral Chroma Decoder & RDC5 (SRAW LT v2, 64 B/tile) Sub-Block + Chroma-Diff Codec ----------

static constexpr uint8_t kRdc4Lut4Clean[16] = {
    0, 16, 32, 48, 64, 80, 96, 112, 128, 144, 160, 176, 192, 208, 224, 242
};

struct Rdc4HalfUnpacked {
    int32_t g_x2[32];
    int32_t g_at_a_x2[32];
    int32_t a_lo_x2[32];
    int32_t a_hi_x2[32];
    int32_t a_mid_x2[32];
    uint8_t ga[32];
    int32_t a_scale;
};

static inline void unpack_rdc4_half30_clean(
    const uint8_t in30[30],
    bool swap_ab,
    const RdcTables &tbl,
    Rdc4HalfUnpacked &u)
{
    uint32_t b_hdr = static_cast<uint32_t>(in30[0]) |
                     (static_cast<uint32_t>(in30[1]) << 8) |
                     (static_cast<uint32_t>(in30[2]) << 16);
    uint32_t b_imin   = b_hdr & 31U;
    int32_t  b_b14_x2 = static_cast<int32_t>(((b_hdr >> 5) & 0x3FFFU) << 1);
    uint32_t b_step   = (b_hdr >> 19) & 0xFU;
    int32_t  b_scale  = kScale14X2[b_step];

    uint32_t a_hdr = static_cast<uint32_t>(in30[3]) |
                     (static_cast<uint32_t>(in30[4]) << 8) |
                     (static_cast<uint32_t>(in30[5]) << 16);
    uint32_t a_imin   = (a_hdr >> 1) & 31U;
    int32_t  a_b14_x2 = static_cast<int32_t>(((a_hdr >> 6) & 0x3FFFU) << 1);
    uint32_t a_step   = (a_hdr >> 20) & 0xFU;
    int32_t  a_scale  = kScale14X2[a_step];
    u.a_scale = a_scale;

    uint8_t vb32[32];
    for (int i = 0; i < 16; ++i) {
        uint8_t b = in30[6 + i];
        vb32[i * 2 + 0] = kRdc4Lut4Clean[b & 0xFU];
        if (i * 2 + 1 < 31) vb32[i * 2 + 1] = kRdc4Lut4Clean[b >> 4];
    }
    vb32[31] = 0U;

    uint8_t qa_lo[32], qa_hi[32], qa_mid[32];
    for (int i = 0; i < 8; ++i) {
        uint8_t b = in30[22 + i];
        for (int s = 0; s < 4; ++s) {
            int idx = i * 4 + s;
            uint8_t code = (b >> (s * 2)) & 3U;
            if ((i & 1) == 0 && s == 0) {
                bool hi_half = (code >= 2U);
                qa_lo[idx]  = hi_half ? 64U : 0U;
                qa_hi[idx]  = hi_half ? 127U : 63U;
                qa_mid[idx] = hi_half ? 96U : 32U;
            } else {
                qa_lo[idx]  = static_cast<uint8_t>(code * 32U);
                qa_hi[idx]  = static_cast<uint8_t>(code * 32U + 31U);
                qa_mid[idx] = static_cast<uint8_t>(code * 32U + 16U);
            }
        }
    }
    qa_lo[31] = 0U; qa_hi[31] = 0U; qa_mid[31] = 0U;

    const uint8_t *ga = tbl.imin_gather[a_imin];
    const uint8_t *gb = tbl.imin_gather[b_imin];
    for (int k = 0; k < 32; ++k) {
        u.ga[k] = ga[k];
        u.g_x2[k] = std::clamp<int32_t>(b_b14_x2 + static_cast<int32_t>(vb32[gb[k]]) * b_scale, 0, 32768);
        uint8_t ai = ga[k];
        if (ai == 31U) {
            u.a_lo_x2[k] = u.a_hi_x2[k] = u.a_mid_x2[k] = std::clamp<int32_t>(a_b14_x2, 0, 32768);
        } else {
            u.a_lo_x2[k]  = std::clamp<int32_t>(a_b14_x2 + static_cast<int32_t>(qa_lo[ai])  * a_scale, 0, 32768);
            u.a_hi_x2[k]  = std::clamp<int32_t>(a_b14_x2 + static_cast<int32_t>(qa_hi[ai])  * a_scale, 0, 32768);
            u.a_mid_x2[k] = std::clamp<int32_t>(a_b14_x2 + static_cast<int32_t>(qa_mid[ai]) * a_scale, 0, 32768);
        }
    }
    for (int k = 0; k < 32; ++k) {
        u.g_at_a_x2[k] = (!swap_ab)
            ? ((k > 0)  ? ((u.g_x2[k - 1] + u.g_x2[k]) >> 1) : u.g_x2[0])
            : ((k < 31) ? ((u.g_x2[k] + u.g_x2[k + 1]) >> 1) : u.g_x2[31]);
    }
}

struct Rdc4TileDualBucket {
    int16_t  lo_g_x2;
    int16_t  lo_diff_x2;
    int16_t  hi_g_x2;
    int16_t  hi_diff_x2;
    uint16_t a_scale;
    uint16_t lo_w;
    uint16_t hi_w;
};

static inline Rdc4TileDualBucket summarize_rdc4_half30(
    const uint8_t in30[30],
    bool swap_ab,
    const RdcTables &tbl)
{
    uint32_t b_hdr = static_cast<uint32_t>(in30[0]) |
                     (static_cast<uint32_t>(in30[1]) << 8) |
                     (static_cast<uint32_t>(in30[2]) << 16);
    uint32_t b_imin   = b_hdr & 31U;
    int32_t  b_b14_x2 = static_cast<int32_t>(((b_hdr >> 5) & 0x3FFFU) << 1);
    int32_t  b_scale  = kScale14X2[(b_hdr >> 19) & 0xFU];

    uint32_t a_hdr = static_cast<uint32_t>(in30[3]) |
                     (static_cast<uint32_t>(in30[4]) << 8) |
                     (static_cast<uint32_t>(in30[5]) << 16);
    uint32_t a_imin   = (a_hdr >> 1) & 31U;
    int32_t  a_b14_x2 = static_cast<int32_t>(((a_hdr >> 6) & 0x3FFFU) << 1);
    int32_t  a_scale  = kScale14X2[(a_hdr >> 20) & 0xFU];

    uint8_t vb32[32];
    for (int i = 0; i < 16; ++i) {
        uint8_t b = in30[6 + i];
        vb32[i * 2 + 0] = kRdc4Lut4Clean[b & 0xFU];
        if (i * 2 + 1 < 31) vb32[i * 2 + 1] = kRdc4Lut4Clean[b >> 4];
    }
    vb32[31] = 0U;

    uint8_t qa_mid[32];
    for (int i = 0; i < 8; ++i) {
        uint8_t b = in30[22 + i];
        for (int s = 0; s < 4; ++s) {
            int idx = i * 4 + s;
            uint8_t code = (b >> (s * 2)) & 3U;
            if ((i & 1) == 0 && s == 0) qa_mid[idx] = (code >= 2U) ? 96U : 32U;
            else                        qa_mid[idx] = static_cast<uint8_t>(code * 32U + 16U);
        }
    }
    qa_mid[31] = 0U;

    const uint8_t *ga = tbl.imin_gather[a_imin];
    const uint8_t *gb = tbl.imin_gather[b_imin];
    int32_t gx2[32], g_at_a[32];
    int32_t gmin = 32768, gmax = 0;
    for (int k = 0; k < 32; ++k) {
        gx2[k] = std::clamp<int32_t>(b_b14_x2 + static_cast<int32_t>(vb32[gb[k]]) * b_scale, 0, 32768);
    }
    for (int k = 0; k < 32; ++k) {
        int32_t ga_v = (!swap_ab)
            ? ((k > 0)  ? ((gx2[k - 1] + gx2[k]) >> 1) : gx2[0])
            : ((k < 31) ? ((gx2[k] + gx2[k + 1]) >> 1) : gx2[31]);
        g_at_a[k] = ga_v;
        if (ga_v < gmin) gmin = ga_v;
        if (ga_v > gmax) gmax = ga_v;
    }
    int32_t gsplit = (gmin + gmax) >> 1;
    uint32_t base_q = (a_scale <= 8) ? 96U : (a_scale <= 16) ? 64U : (a_scale <= 32) ? 32U : (a_scale <= 64) ? 10U : (a_scale <= 128) ? 3U : 1U;

    int64_t lg = 0, ld = 0, lw = 0;
    int64_t hg = 0, hd = 0, hw = 0;
    for (int k = 0; k < 32; ++k) {
        uint8_t ai = ga[k];
        int32_t a_mid = (ai == 31U)
            ? std::clamp<int32_t>(a_b14_x2, 0, 32768)
            : std::clamp<int32_t>(a_b14_x2 + static_cast<int32_t>(qa_mid[ai]) * a_scale, 0, 32768);
        int32_t w = (ai == 31U) ? 96 : static_cast<int32_t>(((((ai & 7U) == 0U) ? 1U : 3U) * base_q) / 3U + 1U);
        int32_t diff = a_mid - g_at_a[k];
        if (g_at_a[k] <= gsplit) {
            lg += static_cast<int64_t>(g_at_a[k]) * w; ld += static_cast<int64_t>(diff) * w; lw += w;
        } else {
            hg += static_cast<int64_t>(g_at_a[k]) * w; hd += static_cast<int64_t>(diff) * w; hw += w;
        }
    }
    if (hw == 0) { hg = lg; hd = ld; hw = lw; }
    if (lw == 0) { lg = hg; ld = hd; lw = hw; }

    Rdc4TileDualBucket s{};
    s.lo_g_x2    = static_cast<int16_t>(std::clamp<int64_t>(lg / std::max<int64_t>(1, lw), 0, 32767));
    s.lo_diff_x2 = static_cast<int16_t>(std::clamp<int64_t>(ld / std::max<int64_t>(1, lw), -16384, 16384));
    s.hi_g_x2    = static_cast<int16_t>(std::clamp<int64_t>(hg / std::max<int64_t>(1, hw), 0, 32767));
    s.hi_diff_x2 = static_cast<int16_t>(std::clamp<int64_t>(hd / std::max<int64_t>(1, hw), -16384, 16384));
    s.a_scale    = static_cast<uint16_t>(a_scale);
    s.lo_w       = static_cast<uint16_t>(std::min<int64_t>(65535, std::max<int64_t>(1, lw / 8)));
    s.hi_w       = static_cast<uint16_t>(std::min<int64_t>(65535, std::max<int64_t>(1, hw / 8)));
    return s;
}

static inline void decode_rdc4_half30_2d_bilateral(
    uint32_t rh,
    uint32_t ct,
    uint32_t rows_half,
    uint32_t cols_tile,
    const uint8_t in30[30],
    bool swap_ab,
    const Rdc4TileDualBucket *sgrid,
    const RdcTables &tbl,
    uint16_t *dst64)
{
    Rdc4HalfUnpacked u;
    unpack_rdc4_half30_clean(in30, swap_ab, tbl, u);

    int32_t local_diff[32];
    for (int k = 0; k < 32; ++k) {
        local_diff[k] = u.a_mid_x2[k] - u.g_at_a_x2[k];
    }

    for (int k = 0; k < 32; ++k) {
        int32_t bx2 = u.g_x2[k];
        int32_t ax2 = u.a_mid_x2[k];
        uint8_t ai  = u.ga[k];

        if (ai == 31U) {
            ax2 = u.a_lo_x2[k]; // Exact 14-bit minimum anchor
        } else {
            // Sony x2 domain is piecewise logarithmic (4096 units = 1.0 EV stop across midtones/highlights)
            int32_t half_bin = (u.a_hi_x2[k] - u.a_lo_x2[k]) >> 1;
            bool is_1bit = ((ai & 7U) == 0U);

            if (u.a_scale <= 12) {
                if (is_1bit && u.a_scale >= 6) {
                    int kL = (k > 0) ? (k - 1) : (k + 1);
                    int kR = (k < 31) ? (k + 1) : (k - 1);
                    int32_t avg_d = (local_diff[kL] + local_diff[kR]) >> 1;
                    ax2 = std::clamp<int32_t>(u.g_at_a_x2[k] + avg_d, u.a_lo_x2[k], u.a_hi_x2[k]);
                }
            } else if (half_bin >= 200) {
                int32_t gp = u.g_at_a_x2[k];
                float w_tot = 0.0f;
                float d_tot = 0.0f;

                if (u.a_scale <= 48) {
                    float intra_q = (u.a_scale <= 16) ? 40.0f : (u.a_scale <= 24) ? 22.0f : (u.a_scale <= 32) ? 10.0f : 4.0f;
                    int m0 = std::max(0, k - 4), m1 = std::min(31, k + 4);
                    for (int m = m0; m <= m1; ++m) {
                        if (m == k) continue;
                        uint8_t mai = u.ga[m];
                        if (mai != 31U && (mai & 7U) == 0U) continue;
                        int32_t dg = std::abs(u.g_at_a_x2[m] - gp);
                        if (dg < 2200) {
                            float wm = ((mai == 31U) ? 80.0f : intra_q) * (1.0f - static_cast<float>(dg) * (1.0f / 2200.0f));
                            int32_t md = (mai == 31U) ? (u.a_lo_x2[m] - u.g_at_a_x2[m]) : local_diff[m];
                            d_tot += wm * static_cast<float>(md);
                            w_tot += wm;
                        }
                    }
                }

                int r0 = std::max(0, static_cast<int>(rh) - 8);
                int r1 = std::min(static_cast<int>(rows_half) - 1, static_cast<int>(rh) + 8);
                int c0 = std::max(0, static_cast<int>(ct) - 2);
                int c1 = std::min(static_cast<int>(cols_tile) - 1, static_cast<int>(ct) + 2);
                for (int nr = r0; nr <= r1; ++nr) {
                    float wy = 1.0f / (1.0f + 0.30f * static_cast<float>(std::abs(nr - static_cast<int>(rh))));
                    for (int nc = c0; nc <= c1; ++nc) {
                        float wx = 1.0f / (1.0f + 0.75f * static_cast<float>(std::abs(nc - static_cast<int>(ct))));
                        const Rdc4TileDualBucket &ns = sgrid[static_cast<size_t>(nr) * cols_tile + static_cast<size_t>(nc)];
                        int32_t dg0 = std::abs(static_cast<int32_t>(ns.lo_g_x2) - gp);
                        if (dg0 < 3200) {
                            float wl = 1.0f - static_cast<float>(dg0) * (1.0f / 3200.0f);
                            float w = static_cast<float>(ns.lo_w) * wy * wx * wl * wl;
                            d_tot += w * static_cast<float>(ns.lo_diff_x2);
                            w_tot += w;
                        }
                        int32_t dg1 = std::abs(static_cast<int32_t>(ns.hi_g_x2) - gp);
                        if (dg1 < 3200) {
                            float wl = 1.0f - static_cast<float>(dg1) * (1.0f / 3200.0f);
                            float w = static_cast<float>(ns.hi_w) * wy * wx * wl * wl;
                            d_tot += w * static_cast<float>(ns.hi_diff_x2);
                            w_tot += w;
                        }
                    }
                }

                float pred_diff = (w_tot > 0.5f) ? (d_tot / w_tot) : 0.0f;
                float blend = std::clamp((static_cast<float>(half_bin) - 180.0f) * (1.0f / 520.0f), 0.0f, 1.0f);
                int32_t target_a = gp + static_cast<int32_t>(std::lround(pred_diff));
                int32_t blended_a = static_cast<int32_t>(std::lround((1.0f - blend) * static_cast<float>(ax2) + blend * static_cast<float>(target_a)));
                ax2 = std::clamp<int32_t>(blended_a, u.a_lo_x2[k], u.a_hi_x2[k]);
            }
        }

        if (!swap_ab) {
            dst64[k * 2 + 0] = tbl.inv_compand_u16[ax2];
            dst64[k * 2 + 1] = tbl.inv_compand_u16[bx2];
        } else {
            dst64[k * 2 + 0] = tbl.inv_compand_u16[bx2];
            dst64[k * 2 + 1] = tbl.inv_compand_u16[ax2];
        }
    }
}

static inline void decode_rdc4_frame_2d_bilateral(
    const uint8_t *payload,
    uint32_t width,
    uint32_t height,
    uint16_t *out_bayer)
{
    uint32_t rows_half = height / 2U;
    uint32_t cols_tile = width / 64U;
    const RdcTables &tbl = rdc_tables();

    std::vector<Rdc4TileDualBucket> sum0(static_cast<size_t>(rows_half) * cols_tile);
    std::vector<Rdc4TileDualBucket> sum1(static_cast<size_t>(rows_half) * cols_tile);
    Rdc4TileDualBucket *p_sum0 = sum0.data();
    Rdc4TileDualBucket *p_sum1 = sum1.data();

    auto summarize_row = [&](uint32_t rh) {
        const uint8_t *rs = payload + static_cast<size_t>(rh) * cols_tile * 60U;
        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            p_sum0[static_cast<size_t>(rh) * cols_tile + ct] = summarize_rdc4_half30(rs + ct * 60U + 0U,  false, tbl);
            p_sum1[static_cast<size_t>(rh) * cols_tile + ct] = summarize_rdc4_half30(rs + ct * 60U + 30U, true,  tbl);
        }
    };
    auto decode_row = [&](uint32_t rh) {
        const uint8_t *rs = payload + static_cast<size_t>(rh) * cols_tile * 60U;
        uint16_t *d0 = out_bayer + static_cast<size_t>(rh * 2U + 0U) * width;
        uint16_t *d1 = out_bayer + static_cast<size_t>(rh * 2U + 1U) * width;
        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            decode_rdc4_half30_2d_bilateral(rh, ct, rows_half, cols_tile, rs + ct * 60U + 0U,  false, p_sum0, tbl, d0 + ct * 64U);
            decode_rdc4_half30_2d_bilateral(rh, ct, rows_half, cols_tile, rs + ct * 60U + 30U, true,  p_sum1, tbl, d1 + ct * 64U);
        }
    };

#ifdef __APPLE__
    dispatch_apply(rows_half, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t rh) {
        summarize_row(static_cast<uint32_t>(rh));
    });
    dispatch_apply(rows_half, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t rh) {
        decode_row(static_cast<uint32_t>(rh));
    });
#else
    for (uint32_t rh = 0; rh < rows_half; ++rh) summarize_row(rh);
    for (uint32_t rh = 0; rh < rows_half; ++rh) decode_row(rh);
#endif
}

// RDC5 (SRAW LT v2, raw_fmt = 5, 64 B / 64x2 tile = 32 B / half-row):
// 4 x 16-pixel (8-sample) 12-bit b12 Green sub-blocks + 2 x 32-pixel (16-sample) signed 12-bit Log Chroma-Diff (C - G) sub-blocks.
static constexpr int32_t kRdc5GStep7[16] = {
    0, 1, 2, 4, 7, 12, 20, 32, 50, 76, 112, 162, 230, 320, 440, 586
};
static constexpr int32_t kRdc5CStep3[16] = {
    0, 1, 2, 4, 7, 12, 20, 33, 54, 88, 140, 220, 340, 520, 800, 1366
};

static inline void encode_rdc5_half32_from_b14(
    const int32_t a_b14[32],
    const int32_t g_b14[32],
    bool swap_ab,
    uint8_t out32[32])
{
    int32_t g12[32], g12_rec[32];
    for (int k = 0; k < 32; ++k) {
        g12[k] = std::clamp<int32_t>((g_b14[k] + 2) >> 2, 0, 4095);
    }
    for (int s = 0; s < 4; ++s) {
        int32_t gmin = 4095, gmax = 0;
        for (int j = 0; j < 8; ++j) {
            int32_t v = g12[s * 8 + j];
            if (v < gmin) gmin = v;
            if (v > gmax) gmax = v;
        }
        int32_t span = gmax - gmin;
        uint32_t sidx = 15U;
        for (uint32_t i = 0; i < 16U; ++i) {
            if (7 * kRdc5GStep7[i] >= span) { sidx = i; break; }
        }
        int32_t step = kRdc5GStep7[sidx];
        wr_u16(out32 + s * 2, static_cast<uint16_t>((gmin & 0xFFF) | (sidx << 12)));

        uint32_t pack24 = 0U;
        for (int j = 0; j < 8; ++j) {
            int32_t v = g12[s * 8 + j];
            uint32_t q = (step > 0) ? static_cast<uint32_t>(std::clamp<int32_t>((v - gmin + (step >> 1)) / step, 0, 7)) : 0U;
            pack24 |= (q << (j * 3));
            g12_rec[s * 8 + j] = std::clamp<int32_t>(gmin + static_cast<int32_t>(q) * step, 0, 4095);
        }
        out32[8 + s * 3 + 0] = static_cast<uint8_t>(pack24 & 0xFFU);
        out32[8 + s * 3 + 1] = static_cast<uint8_t>((pack24 >> 8) & 0xFFU);
        out32[8 + s * 3 + 2] = static_cast<uint8_t>((pack24 >> 16) & 0xFFU);
    }

    int32_t dc12[32];
    for (int k = 0; k < 32; ++k) {
        int32_t a12 = std::clamp<int32_t>((a_b14[k] + 2) >> 2, 0, 4095);
        int32_t g_at_a = (!swap_ab)
            ? ((k > 0)  ? ((g12_rec[k - 1] + g12_rec[k]) >> 1) : g12_rec[0])
            : ((k < 31) ? ((g12_rec[k] + g12_rec[k + 1]) >> 1) : g12_rec[31]);
        dc12[k] = std::clamp<int32_t>(a12 - g_at_a, -2048, 2047);
    }
    for (int h = 0; h < 2; ++h) {
        int32_t cmin = 2047, cmax = -2048;
        for (int j = 0; j < 16; ++j) {
            int32_t d = dc12[h * 16 + j];
            if (d < cmin) cmin = d;
            if (d > cmax) cmax = d;
        }
        int32_t span = cmax - cmin;
        uint32_t sidx = 15U;
        for (uint32_t i = 0; i < 16U; ++i) {
            if (3 * kRdc5CStep3[i] >= span) { sidx = i; break; }
        }
        int32_t step = kRdc5CStep3[sidx];
        wr_u16(out32 + 20 + h * 2, static_cast<uint16_t>((static_cast<uint16_t>(cmin) & 0xFFFU) | (sidx << 12)));

        uint32_t pack32 = 0U;
        for (int j = 0; j < 16; ++j) {
            int32_t d = dc12[h * 16 + j];
            uint32_t q = (step > 0) ? static_cast<uint32_t>(std::clamp<int32_t>((d - cmin + (step >> 1)) / step, 0, 3)) : 0U;
            pack32 |= (q << (j * 2));
        }
        wr_u32(out32 + 24 + h * 4, pack32);
    }
}

static inline void decode_rdc5_lt_half32(
    const uint8_t in32[32],
    uint16_t *dst_row64,
    bool swap_ab,
    const RdcTables &tbl)
{
    int32_t g12[32];
    for (int s = 0; s < 4; ++s) {
        uint16_t hdr  = rd_u16(in32 + s * 2);
        int32_t  gmin = static_cast<int32_t>(hdr & 0xFFFU);
        int32_t  step = kRdc5GStep7[(hdr >> 12) & 0xFU];
        uint32_t pack24 = static_cast<uint32_t>(in32[8 + s * 3 + 0]) |
                          (static_cast<uint32_t>(in32[8 + s * 3 + 1]) << 8) |
                          (static_cast<uint32_t>(in32[8 + s * 3 + 2]) << 16);
        for (int j = 0; j < 8; ++j) {
            uint32_t q = (pack24 >> (j * 3)) & 7U;
            g12[s * 8 + j] = std::clamp<int32_t>(gmin + static_cast<int32_t>(q) * step, 0, 4095);
        }
    }
    for (int h = 0; h < 2; ++h) {
        uint16_t chdr = rd_u16(in32 + 20 + h * 2);
        int32_t  cmin = static_cast<int32_t>(chdr & 0xFFFU);
        if (cmin & 0x800) cmin -= 4096;
        int32_t  step = kRdc5CStep3[(chdr >> 12) & 0xFU];
        uint32_t pack32 = rd_u32(in32 + 24 + h * 4);
        for (int j = 0; j < 16; ++j) {
            int k = h * 16 + j;
            uint32_t q = (pack32 >> (j * 2)) & 3U;
            int32_t g_at_a = (!swap_ab)
                ? ((k > 0)  ? ((g12[k - 1] + g12[k]) >> 1) : g12[0])
                : ((k < 31) ? ((g12[k] + g12[k + 1]) >> 1) : g12[31]);
            int32_t a12 = std::clamp<int32_t>(g_at_a + cmin + static_cast<int32_t>(q) * step, 0, 4095);
            int32_t ax2 = a12 << 3;
            int32_t bx2 = g12[k] << 3;
            if (!swap_ab) {
                dst_row64[k * 2 + 0] = tbl.inv_compand_u16[ax2];
                dst_row64[k * 2 + 1] = tbl.inv_compand_u16[bx2];
            } else {
                dst_row64[k * 2 + 0] = tbl.inv_compand_u16[bx2];
                dst_row64[k * 2 + 1] = tbl.inv_compand_u16[ax2];
            }
        }
    }
}

static inline void transcode_rdc6_to_rdc5_lt(
    const uint8_t *rdc6_src,
    uint32_t width,
    uint32_t height,
    uint8_t *out_lt64)
{
    uint32_t rows_half = height / 2U;
    uint32_t cols_tile = width / 64U;
    const RdcTables &tbl = rdc_tables();

    auto unpack_half_b14 = [&tbl](const uint8_t half[64], int32_t a_b14[32], int32_t g_b14[32]) {
        uint64_t w0 = rd_u64(half);
        uint32_t b_step   = static_cast<uint32_t>((w0 >> 59) & 0xFU);
        int32_t  b_b14_x2 = static_cast<int32_t>(((w0 >> 45) & 0x3FFFU) << 1);
        uint32_t b_imin   = static_cast<uint32_t>((w0 >> 40) & 31U);
        int32_t  b_scale  = kScale14X2[b_step];

        uint8_t vb32[32];
        for (int i = 0; i < 31; ++i) vb32[i] = half[kIdxB[i]];
        vb32[31] = 0U;

        uint32_t a_step   = static_cast<uint32_t>((w0 >> 28) & 0xFU);
        int32_t  a_b14_x2 = static_cast<int32_t>(((w0 >> 14) & 0x3FFFU) << 1);
        uint32_t a_imin   = static_cast<uint32_t>((w0 >> 9) & 31U);
        int32_t  a_scale  = kScale14X2[a_step];

        uint8_t buf29[29];
        buf29[0] = static_cast<uint8_t>(half[1] & 1U);
        buf29[1] = half[0];
        for (int i = 0; i < 26; ++i) buf29[2 + i] = half[kIdxA[i]];
        buf29[28] = 0U;

        uint8_t va32[32];
        for (int g = 0; g < 4; ++g) {
            const uint8_t *gp = buf29 + g * 7;
            uint8_t *vp = va32 + g * 8;
            vp[0] = static_cast<uint8_t>(((gp[0] << 6) | (gp[1] >> 2)) & 0x7FU);
            vp[1] = static_cast<uint8_t>(((gp[1] << 5) | (gp[2] >> 3)) & 0x7FU);
            vp[2] = static_cast<uint8_t>(((gp[2] << 4) | (gp[3] >> 4)) & 0x7FU);
            vp[3] = static_cast<uint8_t>(((gp[3] << 3) | (gp[4] >> 5)) & 0x7FU);
            vp[4] = static_cast<uint8_t>(((gp[4] << 2) | (gp[5] >> 6)) & 0x7FU);
            vp[5] = static_cast<uint8_t>(((gp[5] << 1) | (gp[6] >> 7)) & 0x7FU);
            vp[6] = static_cast<uint8_t>(gp[6] & 0x7FU);
            vp[7] = static_cast<uint8_t>((gp[7] >> 1) & 0x7FU);
        }
        va32[31] = 0U;

        const uint8_t *ga = tbl.imin_gather[a_imin];
        const uint8_t *gb = tbl.imin_gather[b_imin];
        for (int k = 0; k < 32; ++k) {
            a_b14[k] = std::clamp<int32_t>((a_b14_x2 + static_cast<int32_t>(va32[ga[k]]) * a_scale + 1) >> 1, 0, 16383);
            g_b14[k] = std::clamp<int32_t>((b_b14_x2 + static_cast<int32_t>(vb32[gb[k]]) * b_scale + 1) >> 1, 0, 16383);
        }
    };

    for (uint32_t rh = 0; rh < rows_half; ++rh) {
        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            const uint8_t *tile = rdc6_src + (static_cast<size_t>(rh) * cols_tile + ct) * 128U;
            uint8_t h0[64], h1[64];
            for (int blk = 0; blk < 8; ++blk) {
                std::memcpy(h0 + blk * 8, tile + blk * 16 + 0, 8);
                std::memcpy(h1 + blk * 8, tile + blk * 16 + 8, 8);
            }
            int32_t a0[32], g0[32], a1[32], g1[32];
            unpack_half_b14(h0, a0, g0);
            unpack_half_b14(h1, a1, g1);
            uint8_t *dst64 = out_lt64 + (static_cast<size_t>(rh) * cols_tile + ct) * 64U;
            encode_rdc5_half32_from_b14(a0, g0, false, dst64 + 0);
            encode_rdc5_half32_from_b14(a1, g1, true,  dst64 + 32);
        }
    }
}

// ---------- RDC7 (SRAW LT v3, raw_fmt = 7, 1-Pass Sub-Range Boosted Green + C-G Chroma-Diff VBR) ----------
static constexpr int32_t kRdc7CStep1[16] = {
    0, 2, 4, 7, 12, 20, 32, 48, 70, 100, 140, 200, 280, 400, 560, 800
};

struct Rdc7HalfDec {
    int32_t g_lo[32];
    int32_t g_mid[32];
    int32_t g_hi[32];
    int32_t dc_b12[32];
    uint8_t b_mode;
    uint8_t c_mode;
};

static inline uint32_t rdc7_half_byte_len(uint8_t mb) {
    static constexpr uint8_t kBBytes[8] = { 2U, 7U, 11U, 15U, 19U, 20U, 20U, 20U };
    static constexpr uint8_t kCBytes[4] = { 2U, 3U, 6U, 12U };
    return 1U + static_cast<uint32_t>(kBBytes[mb & 7U]) + static_cast<uint32_t>(kCBytes[(mb >> 4) & 3U]);
}

static inline uint32_t decode_rdc7_half(
    const uint8_t *in,
    uint32_t avail,
    const RdcTables &tbl,
    Rdc7HalfDec &u)
{
    if (avail < 5U) {
        std::memset(&u, 0, sizeof(u));
        return avail;
    }
    uint8_t mb = in[0];
    uint32_t need = rdc7_half_byte_len(mb);
    if (need > avail) {
        std::memset(&u, 0, sizeof(u));
        return avail;
    }
    uint32_t b_mode  = mb & 7U;
    uint32_t b_sh_hi = (mb >> 3) & 1U;
    uint32_t c_mode  = (mb >> 4) & 3U;
    uint32_t pos = 1U;
    u.b_mode = static_cast<uint8_t>(b_mode);
    u.c_mode = static_cast<uint8_t>(c_mode);

    if (b_mode == 0U) {
        int32_t b_x2 = std::clamp<int32_t>(static_cast<int32_t>(rd_u16(in + pos)) << 1, 0, 32768);
        pos += 2U;
        for (int k = 0; k < 32; ++k) u.g_lo[k] = u.g_mid[k] = u.g_hi[k] = b_x2;
    } else if (b_mode <= 4U) {
        uint32_t bh = static_cast<uint32_t>(in[pos]) |
                      (static_cast<uint32_t>(in[pos + 1U]) << 8) |
                      (static_cast<uint32_t>(in[pos + 2U]) << 16);
        pos += 3U;
        uint32_t b_imin   = bh & 31U;
        int32_t  b_x2     = static_cast<int32_t>(((bh >> 5) & 0x3FFFU) << 1);
        uint32_t b_step   = (bh >> 19) & 0xFU;
        uint32_t b_sub_sh = ((bh >> 23) & 1U) | (b_sh_hi << 1);
        int32_t  b_sc     = kScale14X2[b_step];

        uint8_t vb_lo[32] = {0}, vb_mid[32] = {0}, vb_hi[32] = {0};
        if (b_mode == 1U) {
            uint32_t pk = rd_u32(in + pos);
            pos += 4U;
            for (int i = 0; i < 31; ++i) {
                uint32_t q = (pk >> i) & 1U;
                vb_lo[i]  = static_cast<uint8_t>((q * 128U) >> b_sub_sh);
                vb_mid[i] = static_cast<uint8_t>((q * 128U + 64U) >> b_sub_sh);
                vb_hi[i]  = static_cast<uint8_t>((q * 128U + 127U) >> b_sub_sh);
            }
        } else if (b_mode == 2U) {
            uint64_t pk = rd_u64(in + pos);
            pos += 8U;
            for (int i = 0; i < 31; ++i) {
                uint32_t q = static_cast<uint32_t>((pk >> (i * 2)) & 3ULL);
                vb_lo[i]  = static_cast<uint8_t>((q * 64U) >> b_sub_sh);
                vb_mid[i] = static_cast<uint8_t>((q * 64U + 32U) >> b_sub_sh);
                vb_hi[i]  = static_cast<uint8_t>((q * 64U + 63U) >> b_sub_sh);
            }
        } else if (b_mode == 3U) {
            for (int g = 0; g < 4; ++g) {
                uint32_t pk = static_cast<uint32_t>(in[pos]) |
                              (static_cast<uint32_t>(in[pos + 1U]) << 8) |
                              (static_cast<uint32_t>(in[pos + 2U]) << 16);
                pos += 3U;
                for (int j = 0; j < 8; ++j) {
                    int idx = g * 8 + j;
                    if (idx < 31) {
                        uint32_t q = (pk >> (j * 3)) & 7U;
                        vb_lo[idx]  = static_cast<uint8_t>((q * 32U) >> b_sub_sh);
                        vb_mid[idx] = static_cast<uint8_t>((q * 32U + 16U) >> b_sub_sh);
                        vb_hi[idx]  = static_cast<uint8_t>((q * 32U + 31U) >> b_sub_sh);
                    }
                }
            }
        } else {
            for (int i = 0; i < 16; ++i) {
                uint8_t b = in[pos++];
                uint32_t q0 = b & 0xFU, q1 = b >> 4;
                vb_lo[i * 2]  = static_cast<uint8_t>((q0 * 16U) >> b_sub_sh);
                vb_mid[i * 2] = static_cast<uint8_t>((q0 * 16U + 8U) >> b_sub_sh);
                vb_hi[i * 2]  = static_cast<uint8_t>((q0 * 16U + 15U) >> b_sub_sh);
                if (i * 2 + 1 < 31) {
                    vb_lo[i * 2 + 1]  = static_cast<uint8_t>((q1 * 16U) >> b_sub_sh);
                    vb_mid[i * 2 + 1] = static_cast<uint8_t>((q1 * 16U + 8U) >> b_sub_sh);
                    vb_hi[i * 2 + 1]  = static_cast<uint8_t>((q1 * 16U + 15U) >> b_sub_sh);
                }
            }
        }
        const uint8_t *gb = tbl.imin_gather[b_imin];
        for (int k = 0; k < 32; ++k) {
            uint8_t bi = gb[k];
            if (bi == 31U) {
                u.g_lo[k] = u.g_mid[k] = u.g_hi[k] = std::clamp<int32_t>(b_x2, 0, 32768);
            } else {
                u.g_lo[k]  = std::clamp<int32_t>(b_x2 + static_cast<int32_t>(vb_lo[bi])  * b_sc, 0, 32768);
                u.g_mid[k] = std::clamp<int32_t>(b_x2 + static_cast<int32_t>(vb_mid[bi]) * b_sc, 0, 32768);
                u.g_hi[k]  = std::clamp<int32_t>(b_x2 + static_cast<int32_t>(vb_hi[bi])  * b_sc, 0, 32768);
            }
        }
    } else {
        uint64_t ghdr = rd_u64(in + pos);
        const uint8_t *gp = in + pos + 8U;
        pos += 20U;
        for (int s = 0; s < 4; ++s) {
            uint32_t sh = static_cast<uint32_t>((ghdr >> (s * 16)) & 0xFFFFU);
            int32_t gmin = static_cast<int32_t>(sh & 0xFFFU);
            int32_t gst  = kRdc5GStep7[(sh >> 12) & 0xFU];
            uint32_t pk = static_cast<uint32_t>(gp[s * 3]) |
                          (static_cast<uint32_t>(gp[s * 3 + 1]) << 8) |
                          (static_cast<uint32_t>(gp[s * 3 + 2]) << 16);
            for (int j = 0; j < 8; ++j) {
                int k = s * 8 + j;
                int32_t b12 = std::min<int32_t>(4095, gmin + static_cast<int32_t>((pk >> (j * 3)) & 7U) * gst);
                u.g_lo[k] = u.g_mid[k] = u.g_hi[k] = b12 << 3;
            }
        }
    }

    if (c_mode == 0U) {
        int32_t mean_dc = static_cast<int16_t>(rd_u16(in + pos));
        pos += 2U;
        for (int k = 0; k < 32; ++k) u.dc_b12[k] = mean_dc;
    } else if (c_mode == 1U) {
        uint32_t pk24 = static_cast<uint32_t>(in[pos]) |
                        (static_cast<uint32_t>(in[pos + 1U]) << 8) |
                        (static_cast<uint32_t>(in[pos + 2U]) << 16);
        pos += 3U;
        int32_t mL = static_cast<int32_t>(pk24 & 0xFFFU); if (mL & 0x800) mL -= 4096;
        int32_t mR = static_cast<int32_t>((pk24 >> 12) & 0xFFFU); if (mR & 0x800) mR -= 4096;
        for (int k = 0; k < 32; ++k) {
            int32_t num = (2 * k - 15) * (mR - mL);
            u.dc_b12[k] = std::clamp<int32_t>(mL + ((num >= 0) ? ((num + 16) / 32) : ((num - 16) / 32)), -2048, 2047);
        }
    } else if (c_mode == 2U) {
        uint16_t chdr = rd_u16(in + pos);
        uint32_t pk32 = rd_u32(in + pos + 2U);
        pos += 6U;
        int32_t cmin = static_cast<int32_t>(chdr & 0xFFFU); if (cmin & 0x800) cmin -= 4096;
        int32_t cst  = kRdc7CStep1[(chdr >> 12) & 0xFU];
        for (int k = 0; k < 32; ++k) u.dc_b12[k] = cmin + static_cast<int32_t>((pk32 >> k) & 1U) * cst;
    } else {
        uint32_t chdr = rd_u32(in + pos);
        uint32_t cp0  = rd_u32(in + pos + 4U);
        uint32_t cp1  = rd_u32(in + pos + 8U);
        pos += 12U;
        for (int s = 0; s < 2; ++s) {
            uint32_t sh = (chdr >> (s * 16)) & 0xFFFFU;
            int32_t cmin = static_cast<int32_t>(sh & 0xFFFU); if (cmin & 0x800) cmin -= 4096;
            int32_t cst  = kRdc5CStep3[(sh >> 12) & 0xFU];
            uint32_t pk  = (s == 0) ? cp0 : cp1;
            for (int j = 0; j < 16; ++j) u.dc_b12[s * 16 + j] = cmin + static_cast<int32_t>((pk >> (j * 2)) & 3U) * cst;
        }
    }
    return pos;
}

static inline void decode_rdc7_row(
    const uint8_t *row_in,
    uint32_t row_len,
    uint32_t cols_tile,
    const RdcTables &tbl,
    uint16_t *dr0,
    uint16_t *dr1)
{
    if (cols_tile == 0U || cols_tile > 128U) return;
    Rdc7HalfDec h0[128], h1[128];
    uint32_t p = 0U;
    for (uint32_t ct = 0; ct < cols_tile; ++ct) {
        p += decode_rdc7_half(row_in + p, (p < row_len) ? (row_len - p) : 0U, tbl, h0[ct]);
        p += decode_rdc7_half(row_in + p, (p < row_len) ? (row_len - p) : 0U, tbl, h1[ct]);

        int32_t gr0[32], gb0[32];
        for (int k = 0; k < 32; ++k) {
            gr0[k] = h0[ct].g_mid[k];
            gb0[k] = h1[ct].g_mid[k];
        }
        for (int k = 0; k < 32; ++k) {
            int32_t hb0 = (h0[ct].g_hi[k] - h0[ct].g_lo[k]) >> 1;
            if (h0[ct].b_mode >= 1U && h0[ct].b_mode <= 2U && hb0 >= 8) {
                int32_t vp = (gb0[k] + gb0[k < 31 ? (k + 1) : 31] + 1) >> 1;
                int32_t hp = (gr0[k > 0 ? (k - 1) : 0] + 2 * gr0[k] + gr0[k < 31 ? (k + 1) : 31] + 2) >> 2;
                int32_t tgt = (std::abs(vp - gr0[k]) <= hb0 + 120) ? ((vp + hp + 1) >> 1) : hp;
                h0[ct].g_mid[k] = std::clamp<int32_t>(tgt, h0[ct].g_lo[k], h0[ct].g_hi[k]);
            }
            int32_t hb1 = (h1[ct].g_hi[k] - h1[ct].g_lo[k]) >> 1;
            if (h1[ct].b_mode >= 1U && h1[ct].b_mode <= 2U && hb1 >= 8) {
                int32_t vp = (gr0[k > 0 ? (k - 1) : 0] + gr0[k] + 1) >> 1;
                int32_t hp = (gb0[k > 0 ? (k - 1) : 0] + 2 * gb0[k] + gb0[k < 31 ? (k + 1) : 31] + 2) >> 2;
                int32_t tgt = (std::abs(vp - gb0[k]) <= hb1 + 120) ? ((vp + hp + 1) >> 1) : hp;
                h1[ct].g_mid[k] = std::clamp<int32_t>(tgt, h1[ct].g_lo[k], h1[ct].g_hi[k]);
            }
        }
    }

    auto emit_half_row = [&](Rdc7HalfDec *hv, bool swap_ab, uint16_t *dst_row) {
        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            Rdc7HalfDec &u = hv[ct];
            if (u.b_mode == 0U) {
                int32_t g_cur  = u.g_mid[0];
                int32_t g_L_nb = (ct > 0U) ? hv[ct - 1U].g_mid[31] : g_cur;
                int32_t g_R_nb = (ct + 1U < cols_tile) ? hv[ct + 1U].g_mid[0] : g_cur;
                bool smL = (ct > 0U && std::abs(g_L_nb - g_cur) <= 320);
                bool smR = (ct + 1U < cols_tile && std::abs(g_R_nb - g_cur) <= 320);
                if (smL || smR) {
                    int32_t eL = smL ? ((g_L_nb + g_cur + 1) >> 1) : g_cur;
                    int32_t eR = smR ? ((g_R_nb + g_cur + 1) >> 1) : g_cur;
                    for (int k = 0; k < 16; ++k) {
                        u.g_mid[k] = std::clamp<int32_t>(eL + (((g_cur - eL) * (2 * k + 1) + 16) >> 5), 0, 32768);
                    }
                    for (int k = 16; k < 32; ++k) {
                        u.g_mid[k] = std::clamp<int32_t>(g_cur + (((eR - g_cur) * (2 * (k - 16) + 1) + 16) >> 5), 0, 32768);
                    }
                }
            }
        }

        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            const Rdc7HalfDec &u = hv[ct];
            int32_t dc_cur = u.dc_b12[0];
            bool smooth_L = (u.c_mode == 0U && ct > 0U && std::abs(hv[ct - 1U].dc_b12[31] - dc_cur) <= 48);
            bool smooth_R = (u.c_mode == 0U && ct + 1U < cols_tile && std::abs(hv[ct + 1U].dc_b12[0] - dc_cur) <= 48);
            int32_t edge_L = smooth_L ? ((hv[ct - 1U].dc_b12[31] + dc_cur) >> 1) : dc_cur;
            int32_t edge_R = smooth_R ? ((hv[ct + 1U].dc_b12[0]  + dc_cur) >> 1) : dc_cur;

            uint16_t *d64 = dst_row + ct * 64U;
            for (int k = 0; k < 32; ++k) {
                int32_t gx2 = u.g_mid[k];
                int32_t ga_x2;
                if (!swap_ab) {
                    int32_t g_prev = (k > 0) ? u.g_mid[k - 1] : ((ct > 0U) ? hv[ct - 1U].g_mid[31] : gx2);
                    ga_x2 = (g_prev + gx2 + 1) >> 1;
                } else {
                    int32_t g_next = (k < 31) ? u.g_mid[k + 1] : ((ct + 1U < cols_tile) ? hv[ct + 1U].g_mid[0] : gx2);
                    ga_x2 = (gx2 + g_next + 1) >> 1;
                }
                int32_t dc = u.dc_b12[k];
                if (u.c_mode == 0U && (smooth_L || smooth_R)) {
                    if (k < 16) dc = edge_L + (((dc_cur - edge_L) * (2 * k + 1)) >> 5);
                    else        dc = dc_cur + (((edge_R - dc_cur) * (2 * (k - 16) + 1)) >> 5);
                }
                int32_t ax2 = std::clamp<int32_t>(ga_x2 + dc * 8, 0, 32768);
                if (!swap_ab) {
                    d64[k * 2 + 0] = tbl.inv_compand_u16[ax2];
                    d64[k * 2 + 1] = tbl.inv_compand_u16[gx2];
                } else {
                    d64[k * 2 + 0] = tbl.inv_compand_u16[gx2];
                    d64[k * 2 + 1] = tbl.inv_compand_u16[ax2];
                }
            }
        }
    };
    emit_half_row(h0, false, dr0);
    emit_half_row(h1, true,  dr1);
}

static inline bool validate_rdc7_header(
    const uint8_t *payload,
    size_t payload_len,
    uint32_t width,
    uint32_t height,
    uint32_t *out_rows_half = nullptr,
    uint32_t *out_cols_tile = nullptr,
    uint32_t *out_total_bytes = nullptr)
{
    if (!payload || (width % 64U) != 0U || (height & 1U) != 0U) return false;
    uint32_t rows_half = height / 2U;
    uint32_t cols_tile = width / 64U;
    if (cols_tile == 0U || cols_tile > 128U || rows_half == 0U) return false;
    size_t min_hdr = 16U + static_cast<size_t>(rows_half + 1U) * 4U;
    if (payload_len < min_hdr) return false;
    if (rd_u32(payload + 0) != kRdc7Magic || payload[4] != 1U) return false;
    if (rd_u16(payload + 6) != rows_half || rd_u16(payload + 8) != cols_tile) return false;
    uint32_t total_bytes = rd_u32(payload + 12);
    if (total_bytes < min_hdr || total_bytes > payload_len) return false;
    uint32_t prev_off = rd_u32(payload + 16U);
    if (prev_off < min_hdr || prev_off > total_bytes) return false;
    for (uint32_t rh = 1U; rh <= rows_half; ++rh) {
        uint32_t cur_off = rd_u32(payload + 16U + rh * 4U);
        if (cur_off < prev_off || cur_off > total_bytes) return false;
        prev_off = cur_off;
    }
    if (out_rows_half) *out_rows_half = rows_half;
    if (out_cols_tile) *out_cols_tile = cols_tile;
    if (out_total_bytes) *out_total_bytes = total_bytes;
    return true;
}

static inline uint32_t encode_rdc7_half_portable(
    const uint8_t half[64],
    bool swap_ab,
    const RdcTables &tbl,
    uint8_t *out)
{
    static constexpr uint8_t kBModeSh[16] = { 0, 0, 0, 1, 1, 1, 2, 2, 3, 5, 5, 5, 5, 5, 5, 5 };
    static constexpr uint8_t kBModeHi[16] = { 0, 0, 1, 1, 1, 2, 2, 3, 5, 5, 5, 5, 5, 5, 5, 5 };

    uint64_t w0     = rd_u64(half);
    uint32_t b_step = static_cast<uint32_t>((w0 >> 59) & 0xFU);
    uint32_t b_b14  = static_cast<uint32_t>((w0 >> 45) & 0x3FFFU);
    uint32_t b_imin = static_cast<uint32_t>((w0 >> 40) & 31U);
    int32_t  b_sc   = kScale14X2[b_step];

    uint32_t a_step = static_cast<uint32_t>((w0 >> 28) & 0xFU);
    uint32_t a_b14  = static_cast<uint32_t>((w0 >> 14) & 0x3FFFU);
    uint32_t a_imin = static_cast<uint32_t>((w0 >> 9) & 31U);
    int32_t  a_sc   = kScale14X2[a_step];

    uint8_t vb[32] = {0};
    uint32_t max_vb = 0U;
    for (int i = 0; i < 31; ++i) {
        vb[i] = half[kIdxB[i]];
        if (vb[i] > max_vb) max_vb = vb[i];
    }

    uint8_t buf29[29] = {0};
    buf29[0] = static_cast<uint8_t>(half[1] & 1U);
    buf29[1] = half[0];
    for (int i = 0; i < 26; ++i) buf29[2 + i] = half[kIdxA[i]];
    uint8_t va[32] = {0};
    for (int g = 0; g < 4; ++g) {
        const uint8_t *gp = buf29 + g * 7;
        uint8_t *vp = va + g * 8;
        vp[0] = static_cast<uint8_t>(((gp[0] << 6) | (gp[1] >> 2)) & 0x7FU);
        vp[1] = static_cast<uint8_t>(((gp[1] << 5) | (gp[2] >> 3)) & 0x7FU);
        vp[2] = static_cast<uint8_t>(((gp[2] << 4) | (gp[3] >> 4)) & 0x7FU);
        vp[3] = static_cast<uint8_t>(((gp[3] << 3) | (gp[4] >> 5)) & 0x7FU);
        vp[4] = static_cast<uint8_t>(((gp[4] << 2) | (gp[5] >> 6)) & 0x7FU);
        vp[5] = static_cast<uint8_t>(((gp[5] << 1) | (gp[6] >> 7)) & 0x7FU);
        vp[6] = static_cast<uint8_t>(gp[6] & 0x7FU);
        vp[7] = static_cast<uint8_t>((gp[7] >> 1) & 0x7FU);
    }
    va[31] = 0U;

    uint32_t b_sub_sh  = 0U;
    uint32_t b_span_x2 = 255U * static_cast<uint32_t>(b_sc);
    if (b_step == 0U) {
        b_span_x2 = max_vb * 2U;
        b_sub_sh  = (max_vb < 32U) ? 3U : ((max_vb < 64U) ? 2U : ((max_vb < 128U) ? 1U : 0U));
    }
    bool deep_sh = (((b_b14 << 1) + b_span_x2) < 6800U);

    uint32_t b_mode = deep_sh ? kBModeSh[b_step] : kBModeHi[b_step];
    uint32_t g0_lim = deep_sh ? 600U : 260U;
    uint32_t g1_lim = deep_sh ? 1400U : 680U;
    if (b_span_x2 <= g0_lim) b_mode = 0U;
    else if (b_mode == 0U)   b_mode = (b_span_x2 <= g1_lim) ? 1U : 2U;

    const uint8_t *gb = tbl.imin_gather[b_imin];
    const uint8_t *ga = tbl.imin_gather[a_imin];
    int32_t gt[32], gr[32], a12[32];
    for (int k = 0; k < 32; ++k) {
        int32_t bx2 = std::clamp<int32_t>(static_cast<int32_t>(b_b14 << 1) + static_cast<int32_t>(vb[gb[k]]) * b_sc, 0, 32768);
        int32_t ax2 = std::clamp<int32_t>(static_cast<int32_t>(a_b14 << 1) + static_cast<int32_t>(va[ga[k]]) * a_sc, 0, 32768);
        gt[k]  = std::min<int32_t>(4095, (bx2 + 4) >> 3);
        a12[k] = std::min<int32_t>(4095, (ax2 + 4) >> 3);
    }

    uint32_t pos = 1U;
    if (b_mode == 0U) {
        b_sub_sh = 0U;
        uint32_t sum_vb = 0U;
        for (int i = 0; i < 31; ++i) sum_vb += vb[i];
        uint32_t b_mean_b14 = std::min<uint32_t>(16383U, b_b14 + ((((sum_vb + 16U) >> 5) * static_cast<uint32_t>(b_sc) + 1U) >> 1));
        wr_u16(out + pos, static_cast<uint16_t>(b_mean_b14));
        pos += 2U;
        int32_t fb12 = static_cast<int32_t>(std::min<uint32_t>(4095U, (b_mean_b14 + 2U) >> 2));
        for (int k = 0; k < 32; ++k) gr[k] = fb12;
    } else if (b_mode <= 3U) {
        uint32_t bh = (b_imin & 31U) | ((b_b14 & 0x3FFFU) << 5) | ((b_step & 0xFU) << 19) | ((b_sub_sh & 1U) << 23);
        out[pos + 0] = static_cast<uint8_t>(bh);
        out[pos + 1] = static_cast<uint8_t>(bh >> 8);
        out[pos + 2] = static_cast<uint8_t>(bh >> 16);
        pos += 3U;
        uint8_t rvb[32] = {0};
        if (b_mode == 1U) {
            uint32_t pk1 = 0U;
            for (int i = 0; i < 31; ++i) {
                uint32_t q = (static_cast<uint32_t>(vb[i]) << b_sub_sh) >> 7;
                if (q > 1U) q = 1U;
                pk1 |= (q << i);
                rvb[i] = static_cast<uint8_t>((q * 128U + 64U) >> b_sub_sh);
            }
            wr_u32(out + pos, pk1);
            pos += 4U;
        } else if (b_mode == 2U) {
            uint64_t pk2 = 0ULL;
            for (int i = 0; i < 31; ++i) {
                uint32_t q = (static_cast<uint32_t>(vb[i]) << b_sub_sh) >> 6;
                if (q > 3U) q = 3U;
                pk2 |= (static_cast<uint64_t>(q) << (i * 2));
                rvb[i] = static_cast<uint8_t>((q * 64U + 32U) >> b_sub_sh);
            }
            wr_u64(out + pos, pk2);
            pos += 8U;
        } else {
            for (int g = 0; g < 4; ++g) {
                uint32_t pk3 = 0U;
                for (int j = 0; j < 8; ++j) {
                    int idx = g * 8 + j;
                    uint32_t q = 0U;
                    if (idx < 31) {
                        q = (static_cast<uint32_t>(vb[idx]) << b_sub_sh) >> 5;
                        if (q > 7U) q = 7U;
                        rvb[idx] = static_cast<uint8_t>((q * 32U + 16U) >> b_sub_sh);
                    }
                    pk3 |= (q << (j * 3));
                }
                out[pos + 0] = static_cast<uint8_t>(pk3);
                out[pos + 1] = static_cast<uint8_t>(pk3 >> 8);
                out[pos + 2] = static_cast<uint8_t>(pk3 >> 16);
                pos += 3U;
            }
        }
        for (int k = 0; k < 32; ++k) {
            uint8_t bi = gb[k];
            int32_t bx2 = (bi == 31U)
                ? std::clamp<int32_t>(static_cast<int32_t>(b_b14 << 1), 0, 32768)
                : std::clamp<int32_t>(static_cast<int32_t>(b_b14 << 1) + static_cast<int32_t>(rvb[bi]) * b_sc, 0, 32768);
            gr[k] = std::min<int32_t>(4095, (bx2 + 4) >> 3);
        }
    } else {
        b_sub_sh = 0U;
        b_mode   = 5U;
        uint64_t ghdr = 0ULL;
        uint8_t pk_bytes[12] = {0};
        for (int s = 0; s < 4; ++s) {
            int32_t gmin = 4095, gmax = 0;
            for (int j = 0; j < 8; ++j) {
                int32_t v = gt[s * 8 + j];
                if (v < gmin) gmin = v;
                if (v > gmax) gmax = v;
            }
            uint32_t si = 15U;
            for (uint32_t i = 0; i < 16U; ++i) {
                if (7 * kRdc5GStep7[i] >= (gmax - gmin)) { si = i; break; }
            }
            int32_t gst = kRdc5GStep7[si];
            ghdr |= (static_cast<uint64_t>((gmin & 0xFFF) | (si << 12)) << (s * 16));
            uint32_t pk = 0U;
            for (int j = 0; j < 8; ++j) {
                int32_t v = gt[s * 8 + j];
                uint32_t q = (gst > 0) ? static_cast<uint32_t>(std::clamp<int32_t>((v - gmin + (gst >> 1)) / gst, 0, 7)) : 0U;
                pk |= (q << (j * 3));
                gr[s * 8 + j] = std::min<int32_t>(4095, gmin + static_cast<int32_t>(q) * gst);
            }
            pk_bytes[s * 3 + 0] = static_cast<uint8_t>(pk);
            pk_bytes[s * 3 + 1] = static_cast<uint8_t>(pk >> 8);
            pk_bytes[s * 3 + 2] = static_cast<uint8_t>(pk >> 16);
        }
        wr_u64(out + pos, ghdr);
        std::memcpy(out + pos + 8U, pk_bytes, 12U);
        pos += 20U;
    }

    int32_t dc[32], dc_tmp[32];
    for (int k = 0; k < 32; ++k) {
        int32_t gat = (!swap_ab) ? ((k > 0) ? ((gt[k - 1] + gt[k]) >> 1) : gt[0])
                                 : ((k < 31) ? ((gt[k] + gt[k + 1]) >> 1) : gt[31]);
        dc[k] = std::clamp<int32_t>(a12[k] - gat, -2048, 2047);
    }
    int32_t cthr = deep_sh ? 140 : 72;
    for (int k = 0; k < 32; ++k) {
        int32_t L = dc[k > 0 ? (k - 1) : 0];
        int32_t R = dc[k < 31 ? (k + 1) : 31];
        if (std::abs(dc[k] - L) <= cthr && std::abs(dc[k] - R) <= cthr) {
            int32_t lr = (L + R + 1) >> 1;
            dc_tmp[k] = (dc[k] + lr + 1) >> 1;
        } else {
            dc_tmp[k] = dc[k];
        }
    }
    for (int k = 0; k < 32; ++k) dc[k] = dc_tmp[k];

    auto calc_bounds = [&](int32_t &cm0, int32_t &cx0, int32_t &cm1, int32_t &cx1) {
        cm0 = 2047; cx0 = -2048; cm1 = 2047; cx1 = -2048;
        for (int k = 0; k < 16; ++k) {
            cm0 = std::min(cm0, dc[k]);      cx0 = std::max(cx0, dc[k]);
            cm1 = std::min(cm1, dc[16 + k]); cx1 = std::max(cx1, dc[16 + k]);
        }
    };
    int32_t cm0, cx0, cm1, cx1;
    calc_bounds(cm0, cx0, cm1, cx1);
    uint32_t cg_flat = deep_sh ? 140U : 48U;
    uint32_t cg_ramp = deep_sh ? 200U : 76U;
    uint32_t cg_1bit = deep_sh ? 260U : 96U;
    uint32_t tot_span = static_cast<uint32_t>(std::max(cx0, cx1) - std::min(cm0, cm1));
    uint32_t max_sub  = static_cast<uint32_t>(std::max(cx0 - cm0, cx1 - cm1));

    if (tot_span > cg_flat && max_sub > cg_ramp) {
        for (int k = 0; k < 32; ++k) {
            int32_t gar = (!swap_ab) ? ((k > 0) ? ((gr[k - 1] + gr[k]) >> 1) : gr[0])
                                     : ((k < 31) ? ((gr[k] + gr[k + 1]) >> 1) : gr[31]);
            dc[k] = std::clamp<int32_t>(a12[k] - gar, -2048, 2047);
        }
        calc_bounds(cm0, cx0, cm1, cx1);
        tot_span = static_cast<uint32_t>(std::max(cx0, cx1) - std::min(cm0, cm1));
    }

    uint32_t c_mode = 0U;
    if (tot_span <= cg_flat) {
        c_mode = 0U;
        int32_t sum_dc = 0;
        for (int k = 0; k < 32; ++k) sum_dc += dc[k];
        int16_t mean_dc = static_cast<int16_t>((sum_dc >= 0) ? ((sum_dc + 16) >> 5) : ((sum_dc - 16) >> 5));
        wr_u16(out + pos, static_cast<uint16_t>(mean_dc));
        pos += 2U;
    } else if (max_sub <= cg_ramp) {
        c_mode = 1U;
        int32_t sL = 0, sR = 0;
        for (int k = 0; k < 16; ++k) { sL += dc[k]; sR += dc[16 + k]; }
        int32_t mL = std::clamp<int32_t>((sL >= 0) ? ((sL + 8) >> 4) : ((sL - 8) >> 4), -2048, 2047);
        int32_t mR = std::clamp<int32_t>((sR >= 0) ? ((sR + 8) >> 4) : ((sR - 8) >> 4), -2048, 2047);
        uint32_t pk24 = (static_cast<uint32_t>(mL) & 0xFFFU) | ((static_cast<uint32_t>(mR) & 0xFFFU) << 12);
        out[pos + 0] = static_cast<uint8_t>(pk24);
        out[pos + 1] = static_cast<uint8_t>(pk24 >> 8);
        out[pos + 2] = static_cast<uint8_t>(pk24 >> 16);
        pos += 3U;
    } else if (tot_span <= cg_1bit) {
        c_mode = 2U;
        int32_t cm = std::min(cm0, cm1);
        uint32_t csi = 15U;
        for (uint32_t i = 0; i < 16U; ++i) {
            if (kRdc7CStep1[i] + (kRdc7CStep1[i] >> 1) >= static_cast<int32_t>(tot_span)) { csi = i; break; }
        }
        wr_u16(out + pos, static_cast<uint16_t>((static_cast<uint16_t>(cm) & 0xFFFU) | (csi << 12)));
        int32_t thr = cm + (kRdc7CStep1[csi] >> 1);
        uint32_t pk32 = 0U;
        for (int k = 0; k < 32; ++k) {
            if (dc[k] > thr) pk32 |= (1U << k);
        }
        wr_u32(out + pos + 2U, pk32);
        pos += 6U;
    } else {
        c_mode = 3U;
        auto pick_c3 = [](int32_t sp) -> uint32_t {
            for (uint32_t i = 0; i < 16U; ++i) if (3 * kRdc5CStep3[i] >= sp) return i;
            return 15U;
        };
        uint32_t csi0 = pick_c3(cx0 - cm0), csi1 = pick_c3(cx1 - cm1);
        uint32_t chdr = (static_cast<uint32_t>((static_cast<uint16_t>(cm0) & 0xFFFU) | (csi0 << 12))) |
                        (static_cast<uint32_t>((static_cast<uint16_t>(cm1) & 0xFFFU) | (csi1 << 12)) << 16);
        wr_u32(out + pos, chdr);
        for (int h = 0; h < 2; ++h) {
            int32_t cm = (h == 0) ? cm0 : cm1;
            int32_t cst = kRdc5CStep3[(h == 0) ? csi0 : csi1];
            uint32_t pk32 = 0U;
            for (int j = 0; j < 16; ++j) {
                int32_t d = dc[h * 16 + j];
                uint32_t q = (cst > 0) ? static_cast<uint32_t>(std::clamp<int32_t>((d - cm + (cst >> 1)) / cst, 0, 3)) : 0U;
                pk32 |= (q << (j * 2));
            }
            wr_u32(out + pos + 4U + h * 4U, pk32);
        }
        pos += 12U;
    }

    out[0] = static_cast<uint8_t>((b_mode & 7U) | (((b_sub_sh >> 1) & 1U) << 3) | ((c_mode & 3U) << 4));
    return pos;
}

static inline void transcode_rdc6_to_rdc7_lt(
    const uint8_t *rdc6_src,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t> &out_rdc7)
{
    uint32_t rows_half = height / 2U;
    uint32_t cols_tile = width / 64U;
    const RdcTables &tbl = rdc_tables();

    uint32_t hdr_bytes = (16U + (rows_half + 1U) * 4U + 15U) & ~15U;
    uint32_t row_stride = ((cols_tile * 68U) + 63U) & ~63U;
    std::vector<uint8_t> row_buf(static_cast<size_t>(rows_half) * row_stride, 0U);
    std::vector<uint32_t> row_lens(rows_half, 0U);

    auto encode_row = [&](uint32_t rh) {
        const uint8_t *src_row = rdc6_src + static_cast<size_t>(rh) * cols_tile * 128U;
        uint8_t *dst_row = row_buf.data() + static_cast<size_t>(rh) * row_stride;
        uint32_t pos = 0U;
        for (uint32_t ct = 0; ct < cols_tile; ++ct) {
            const uint8_t *tile = src_row + ct * 128U;
            uint8_t h0[64], h1[64];
            for (int blk = 0; blk < 8; ++blk) {
                std::memcpy(h0 + blk * 8, tile + blk * 16 + 0, 8);
                std::memcpy(h1 + blk * 8, tile + blk * 16 + 8, 8);
            }
            pos += encode_rdc7_half_portable(h0, false, tbl, dst_row + pos);
            pos += encode_rdc7_half_portable(h1, true,  tbl, dst_row + pos);
        }
        while (pos & 3U) dst_row[pos++] = 0U;
        row_lens[rh] = pos;
    };

#ifdef __APPLE__
    uint8_t *p_rb = row_buf.data();
    uint32_t *p_rl = row_lens.data();
    (void)p_rb; (void)p_rl;
    dispatch_apply(rows_half, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t rh) {
        encode_row(static_cast<uint32_t>(rh));
    });
#else
    for (uint32_t rh = 0; rh < rows_half; ++rh) encode_row(rh);
#endif

    uint32_t cur_off = hdr_bytes;
    for (uint32_t rh = 0; rh < rows_half; ++rh) cur_off += row_lens[rh];
    uint32_t total_bytes = (cur_off + 15U) & ~15U;

    out_rdc7.assign(total_bytes, 0U);
    wr_u32(out_rdc7.data() + 0,  kRdc7Magic);
    out_rdc7[4] = 1U;
    out_rdc7[5] = 0U;
    wr_u16(out_rdc7.data() + 6,  static_cast<uint16_t>(rows_half));
    wr_u16(out_rdc7.data() + 8,  static_cast<uint16_t>(cols_tile));
    wr_u16(out_rdc7.data() + 10, 0U);
    wr_u32(out_rdc7.data() + 12, total_bytes);

    uint32_t wpos = hdr_bytes;
    for (uint32_t rh = 0; rh < rows_half; ++rh) {
        wr_u32(out_rdc7.data() + 16U + rh * 4U, wpos);
        if (row_lens[rh] > 0U) {
            std::memcpy(out_rdc7.data() + wpos, row_buf.data() + static_cast<size_t>(rh) * row_stride, row_lens[rh]);
            wpos += row_lens[rh];
        }
    }
    wr_u32(out_rdc7.data() + 16U + rows_half * 4U, wpos);
}

// Decode full RDC4 (legacy LT), RDC5 (SRAW LT v2), RDC6 (SRAW HQ), RDC7 (SRAW LT v3), or RAW16 frame into contiguous 16-bit RGGB Bayer array
static inline bool decode_bayer_u16(
    const uint8_t *payload,
    size_t payload_len,
    uint32_t width,
    uint32_t height,
    uint32_t raw_fmt,
    uint16_t *out_bayer)
{
    if (raw_fmt == 7U) {
        uint32_t rows_half = 0U, cols_tile = 0U;
        if (!validate_rdc7_header(payload, payload_len, width, height, &rows_half, &cols_tile, nullptr)) {
            return false;
        }
        const RdcTables &tbl = rdc_tables();
        auto decode_lt7_row_pair = [&](uint32_t rh) {
            uint32_t off0 = rd_u32(payload + 16U + rh * 4U);
            uint32_t off1 = rd_u32(payload + 16U + (rh + 1U) * 4U);
            uint16_t *d0 = out_bayer + static_cast<size_t>(rh * 2U + 0U) * width;
            uint16_t *d1 = out_bayer + static_cast<size_t>(rh * 2U + 1U) * width;
            decode_rdc7_row(payload + off0, off1 - off0, cols_tile, tbl, d0, d1);
        };
#ifdef __APPLE__
        dispatch_apply(rows_half, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t rh) {
            decode_lt7_row_pair(static_cast<uint32_t>(rh));
        });
#else
        for (uint32_t rh = 0; rh < rows_half; ++rh) decode_lt7_row_pair(rh);
#endif
        return true;
    }
    if (raw_fmt == 4U) {
        if ((width % 64U) != 0U || (height & 1U) != 0U) return false;
        size_t expected = static_cast<size_t>(height / 2U) * (width / 64U) * 60U;
        if (payload_len < expected) return false;
        decode_rdc4_frame_2d_bilateral(payload, width, height, out_bayer);
        return true;
    }
    if (raw_fmt == 5U) {
        if ((width % 64U) != 0U || (height & 1U) != 0U) return false;
        uint32_t rows_half = height / 2U;
        uint32_t cols_tile = width / 64U;
        size_t expected = static_cast<size_t>(rows_half) * cols_tile * 64U;
        if (payload_len < expected) return false;
        const RdcTables &tbl = rdc_tables();

        auto decode_lt5_row_pair = [&](uint32_t rh) {
            uint16_t *d0 = out_bayer + (rh * 2U + 0U) * width;
            uint16_t *d1 = out_bayer + (rh * 2U + 1U) * width;
            const uint8_t *row_src = payload + static_cast<size_t>(rh) * cols_tile * 64U;
            for (uint32_t ct = 0; ct < cols_tile; ++ct) {
                const uint8_t *tile64 = row_src + ct * 64U;
                decode_rdc5_lt_half32(tile64 + 0,  d0 + ct * 64U, false, tbl);
                decode_rdc5_lt_half32(tile64 + 32, d1 + ct * 64U, true,  tbl);
            }
        };

#ifdef __APPLE__
        dispatch_apply(rows_half, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t rh) {
            decode_lt5_row_pair(static_cast<uint32_t>(rh));
        });
#else
        for (uint32_t rh = 0; rh < rows_half; ++rh) decode_lt5_row_pair(rh);
#endif
        return true;
    }
    if (raw_fmt == 6U) {
        size_t expected = static_cast<size_t>(width) * height;
        if (payload_len < expected || (width % 64U) != 0U || (height & 1U) != 0U) return false;
        const RdcTables &tbl = rdc_tables();
        uint32_t rows_half = height / 2U;
        uint32_t cols_tile = width / 64U;

        auto decode_row_pair = [&](uint32_t rh) {
            uint16_t *d0 = out_bayer + (rh * 2U + 0U) * width;
            uint16_t *d1 = out_bayer + (rh * 2U + 1U) * width;
            const uint8_t *row_src = payload + static_cast<size_t>(rh) * cols_tile * 128U;
            for (uint32_t ct = 0; ct < cols_tile; ++ct) {
                const uint8_t *tile = row_src + ct * 128U;
                uint8_t h0[64], h1[64];
                for (int blk = 0; blk < 8; ++blk) {
                    std::memcpy(h0 + blk * 8, tile + blk * 16 + 0, 8);
                    std::memcpy(h1 + blk * 8, tile + blk * 16 + 8, 8);
                }
                decode_rdc6_half64(h0, d0 + ct * 64U, false, tbl);
                decode_rdc6_half64(h1, d1 + ct * 64U, true,  tbl);
            }
        };

#ifdef __APPLE__
        dispatch_apply(rows_half, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t rh) {
            decode_row_pair(static_cast<uint32_t>(rh));
        });
#else
        for (uint32_t rh = 0; rh < rows_half; ++rh) decode_row_pair(rh);
#endif
        return true;
    }

    if (raw_fmt >= 13U && raw_fmt <= 16U) {
        size_t expected = static_cast<size_t>(width) * height * 2U;
        if (payload_len < expected || (width & 1U) != 0U || (height & 1U) != 0U) return false;
        uint32_t rows_half = height / 2U;
        uint32_t cols_half = width / 2U;
        for (uint32_t rh = 0; rh < rows_half; ++rh) {
            uint16_t *d0 = out_bayer + (rh * 2U + 0U) * width;
            uint16_t *d1 = out_bayer + (rh * 2U + 1U) * width;
            const uint8_t *sp = payload + static_cast<size_t>(rh) * cols_half * 8U;
            for (uint32_t ch = 0; ch < cols_half; ++ch) {
                d0[ch * 2U + 0U] = rd_u16(sp + 0);
                d0[ch * 2U + 1U] = rd_u16(sp + 2);
                d1[ch * 2U + 0U] = rd_u16(sp + 4);
                d1[ch * 2U + 1U] = rd_u16(sp + 6);
                sp += 8;
            }
        }
        return true;
    }
    return false;
}

// ---------- Process-Wide Thread-Safe 8-Frame CPU Bayer LRU Cache ----------

struct CpuCachedBayerEntry {
    uint64_t                                     key = 0;
    uint32_t                                     width = 0;
    uint32_t                                     height = 0;
    std::shared_ptr<const std::vector<uint16_t>> bayer;
};

static inline uint64_t make_bayer_cache_key(
    const std::string &path,
    uint64_t file_size,
    int64_t mtime_sec,
    uint32_t frame_idx)
{
    uint64_t h = fnv1a_64(reinterpret_cast<const uint8_t *>(path.data()), path.size());
    h ^= file_size;
    h *= 0x00000100000001B3ULL;
    h ^= static_cast<uint64_t>(mtime_sec);
    h *= 0x00000100000001B3ULL;
    h ^= (static_cast<uint64_t>(frame_idx) + 1ULL) * 0x9E3779B97F4A7C15ULL;
    h *= 0x00000100000001B3ULL;
    return (h != 0ULL) ? h : 1ULL;
}

static inline std::shared_ptr<const std::vector<uint16_t>> get_cached_or_decode_bayer_u16(
    int fd,
    const ClipInfo &clip,
    uint32_t frame_idx,
    uint64_t cache_key)
{
    if (fd < 0 || !clip.valid || clip.frames.empty()) return nullptr;
    if (frame_idx >= clip.frames.size()) {
        frame_idx = static_cast<uint32_t>(clip.frames.size() - 1U);
    }

    static std::mutex s_cpu_bayer_mu;
    static std::deque<CpuCachedBayerEntry> s_cpu_bayer_lru;
    static constexpr size_t kMaxCpuBayerEntries = 8U;

    if (cache_key != 0ULL) {
        std::lock_guard<std::mutex> lk(s_cpu_bayer_mu);
        for (auto it = s_cpu_bayer_lru.begin(); it != s_cpu_bayer_lru.end(); ++it) {
            if (it->key == cache_key && it->width == clip.width && it->height == clip.height && it->bayer) {
                CpuCachedBayerEntry found = *it;
                s_cpu_bayer_lru.erase(it);
                s_cpu_bayer_lru.push_front(found);
                return found.bayer;
            }
        }
    }

    const FrameEntry &fe = clip.frames[frame_idx];
    std::vector<uint8_t> payload(fe.payload_len);
    if (!pread_exact(fd, payload.data(), payload.size(), fe.file_offset + clip.frame_hdr_size)) {
        return nullptr;
    }

    auto vec = std::make_shared<std::vector<uint16_t>>(static_cast<size_t>(clip.width) * clip.height);
    if (!decode_bayer_u16(payload.data(), payload.size(), clip.width, clip.height, clip.raw_fmt, vec->data())) {
        return nullptr;
    }

    if (cache_key != 0ULL) {
        std::lock_guard<std::mutex> lk(s_cpu_bayer_mu);
        for (const auto &e : s_cpu_bayer_lru) {
            if (e.key == cache_key && e.bayer) return e.bayer;
        }
        s_cpu_bayer_lru.push_front(CpuCachedBayerEntry{cache_key, clip.width, clip.height, vec});
        while (s_cpu_bayer_lru.size() > kMaxCpuBayerEntries) {
            s_cpu_bayer_lru.pop_back();
        }
    }
    return vec;
}

// ---------- Color Science: White Balance, Tint, Exposure EV, Highlight Recovery, S-Log3 & Rec.709 ----------

static inline void compute_wb_gains(float kelvin, float &r_gain, float &g_gain, float &b_gain) {
    // Calibrated around Sony BIONZ XR D55 native RGGB balance (D55 ~ R=2.18, G=1.0, B=1.58)
    float t = std::clamp(kelvin, 2000.0f, 12000.0f);
    float ratio = std::log(t / 5500.0f);
    r_gain = 2.18f * std::exp(0.52f * ratio);
    g_gain = 1.00f;
    b_gain = 1.58f * std::exp(-0.62f * ratio);
}

static inline void compute_camlv_wb_gains(float kelvin, float tint, float &r_gain, float &g_gain, float &b_gain) {
    // Sony IMX510 CAMLV hardware buffer uses a fixed ~5350K sensor pre-gain (measured D65 6500K neutral: R/G=0.909, B/G=1.047).
    float t = std::clamp(kelvin, 2000.0f, 12000.0f);
    float ratio = std::log(t / 6500.0f);
    float tint_g = std::exp2(-std::clamp(tint, -100.0f, 100.0f) / 300.0f);
    r_gain = (1.100f * std::exp(0.52f * ratio)) / tint_g;
    g_gain = 1.000f;
    b_gain = (0.955f * std::exp(-0.62f * ratio)) / tint_g;
}

static inline uint32_t estimate_camlv_clip_awb_kelvin(int fd, const ClipInfo &ci) {
    if (fd < 0 || ci.frames.empty() || ci.active_w < 64U || ci.active_h < 16U) return 6500U;
    const RdcTables &tbl = rdc_tables();
    size_t cand_idx[3] = { 0U, ci.frames.size() / 2U, ci.frames.size() - 1U };
    double neu_r = 0.0, neu_g = 0.0, neu_b = 0.0;
    long neu_cnt = 0;

    for (int si = 0; si < 3; ++si) {
        size_t fi = cand_idx[si];
        if (si > 0 && fi == cand_idx[si - 1]) continue;
        const FrameEntry &fe = ci.frames[fi];
        std::vector<uint8_t> pay(fe.payload_len);
        if (!pread_exact(fd, pay.data(), pay.size(), fe.file_offset + ci.frame_hdr_size)) continue;

        uint32_t rows_half_act = ci.active_h / 2U;
        if (ci.raw_fmt == 4U || ci.raw_fmt == 5U || ci.raw_fmt == 6U) {
            uint32_t cols_tile = ci.width / 64U;
            uint32_t cols_tile_act = ci.active_w / 64U;
            uint32_t tile_bytes = (ci.raw_fmt == 4U) ? 60U : ((ci.raw_fmt == 5U) ? 64U : 128U);
            uint16_t row0[64], row1[64];
            for (uint32_t rh = 4U; rh + 4U < rows_half_act; rh += 8U) {
                const uint8_t *rs = pay.data() + static_cast<size_t>(rh) * cols_tile * tile_bytes;
                for (uint32_t ct = 0U; ct < cols_tile_act; ct += 2U) {
                    const uint8_t *tp = rs + ct * tile_bytes;
                    if (ci.raw_fmt == 4U) {
                        decode_rdc4_lt_half30(tp + 0U,  row0, false, tbl);
                        decode_rdc4_lt_half30(tp + 30U, row1, true,  tbl);
                    } else if (ci.raw_fmt == 5U) {
                        decode_rdc5_lt_half32(tp + 0U,  row0, false, tbl);
                        decode_rdc5_lt_half32(tp + 32U, row1, true,  tbl);
                    } else {
                        uint8_t h0[64], h1[64];
                        for (int blk = 0; blk < 8; ++blk) {
                            std::memcpy(h0 + blk * 8, tp + blk * 16 + 0, 8);
                            std::memcpy(h1 + blk * 8, tp + blk * 16 + 8, 8);
                        }
                        decode_rdc6_half64(h0, row0, false, tbl);
                        decode_rdc6_half64(h1, row1, true,  tbl);
                    }
                    for (int x = 0; x < 64; x += 4) {
                        double r  = static_cast<double>(row0[x])     - static_cast<double>(ci.black_level);
                        double gr = static_cast<double>(row0[x + 1]) - static_cast<double>(ci.black_level);
                        double gb = static_cast<double>(row1[x])     - static_cast<double>(ci.black_level);
                        double b  = static_cast<double>(row1[x + 1]) - static_cast<double>(ci.black_level);
                        double g  = 0.5 * (gr + gb);
                        if (g > 2200.0 && g < 38000.0) {
                            double rg_ratio = r / g;
                            double bg_ratio = b / g;
                            double prod = rg_ratio * bg_ratio;
                            if (rg_ratio > 0.68 && rg_ratio < 1.42 &&
                                bg_ratio > 0.65 && bg_ratio < 1.45 &&
                                prod > 0.84 && prod < 1.12) {
                                double w = std::sqrt(g);
                                neu_r += r * w;
                                neu_g += g * w;
                                neu_b += b * w;
                                ++neu_cnt;
                            }
                        }
                    }
                }
            }
        } else if (ci.raw_fmt == 7U && validate_rdc7_header(pay.data(), pay.size(), ci.width, ci.height)) {
            uint32_t cols_tile = ci.width / 64U;
            std::vector<uint16_t> r0_full(ci.width), r1_full(ci.width);
            for (uint32_t rh = 4U; rh + 4U < rows_half_act; rh += 8U) {
                uint32_t off0 = rd_u32(pay.data() + 16U + rh * 4U);
                uint32_t off1 = rd_u32(pay.data() + 16U + (rh + 1U) * 4U);
                decode_rdc7_row(pay.data() + off0, off1 - off0, cols_tile, tbl, r0_full.data(), r1_full.data());
                for (uint32_t x = 0U; x + 2U <= ci.active_w; x += 8U) {
                    double r  = static_cast<double>(r0_full[x])      - static_cast<double>(ci.black_level);
                    double gr = static_cast<double>(r0_full[x + 1U]) - static_cast<double>(ci.black_level);
                    double gb = static_cast<double>(r1_full[x])      - static_cast<double>(ci.black_level);
                    double b  = static_cast<double>(r1_full[x + 1U]) - static_cast<double>(ci.black_level);
                    double g  = 0.5 * (gr + gb);
                    if (g > 2200.0 && g < 38000.0) {
                        double rg_ratio = r / g;
                        double bg_ratio = b / g;
                        double prod = rg_ratio * bg_ratio;
                        if (rg_ratio > 0.68 && rg_ratio < 1.42 &&
                            bg_ratio > 0.65 && bg_ratio < 1.45 &&
                            prod > 0.84 && prod < 1.12) {
                            double w = std::sqrt(g);
                            neu_r += r * w;
                            neu_g += g * w;
                            neu_b += b * w;
                            ++neu_cnt;
                        }
                    }
                }
            }
        } else if (ci.raw_fmt >= 13U && ci.raw_fmt <= 16U) {
            uint32_t cols_half = ci.width / 2U;
            uint32_t cols_half_act = ci.active_w / 2U;
            for (uint32_t rh = 4U; rh + 4U < rows_half_act; rh += 8U) {
                const uint8_t *rs = pay.data() + static_cast<size_t>(rh) * cols_half * 8U;
                for (uint32_t ch = 0U; ch < cols_half_act; ch += 4U) {
                    const uint8_t *sp = rs + ch * 8U;
                    double r  = static_cast<double>(rd_u16(sp + 0)) - static_cast<double>(ci.black_level);
                    double gr = static_cast<double>(rd_u16(sp + 2)) - static_cast<double>(ci.black_level);
                    double gb = static_cast<double>(rd_u16(sp + 4)) - static_cast<double>(ci.black_level);
                    double b  = static_cast<double>(rd_u16(sp + 6)) - static_cast<double>(ci.black_level);
                    double g  = 0.5 * (gr + gb);
                    if (g > 2200.0 && g < 38000.0) {
                        double rg_ratio = r / g;
                        double bg_ratio = b / g;
                        double prod = rg_ratio * bg_ratio;
                        if (rg_ratio > 0.68 && rg_ratio < 1.42 &&
                            bg_ratio > 0.65 && bg_ratio < 1.45 &&
                            prod > 0.84 && prod < 1.12) {
                            double w = std::sqrt(g);
                            neu_r += r * w;
                            neu_g += g * w;
                            neu_b += b * w;
                            ++neu_cnt;
                        }
                    }
                }
            }
        }
    }

    float est_k = 6500.0f;
    if (neu_cnt >= 60 && neu_r > 0.0 && neu_b > 0.0) {
        float raw_rg = static_cast<float>(neu_g / neu_r);
        float raw_bg = static_cast<float>(neu_g / neu_b);
        float rb_gain_ratio = std::clamp(raw_rg / std::max(0.2f, raw_bg), 0.45f, 2.60f);
        float ln_t = std::log(rb_gain_ratio / 1.1518325f) / 1.14f;
        est_k = std::clamp(6500.0f * std::exp(ln_t), 2800.0f, 8500.0f);
    }
    return static_cast<uint32_t>(std::lround(est_k));
}

static inline void resolve_raw_color_params(
    uint32_t clip_wb_kelvin,
    bool wb_premultiplied,
    ColorOutputMode default_color_mode,
    bool force_linear_709,
    const RawDecodeSettings *settings,
    ColorOutputMode &out_color_mode,
    float &out_rg,
    float &out_gg,
    float &out_bg,
    float &out_exp_gain,
    float &out_hl_recovery,
    float out_matrix[9],
    uint32_t clip_iso = 800U,
    float *out_contrast = nullptr,
    float *out_saturation = nullptr)
{
    ColorOutputMode cm = default_color_mode;
    float ev   = 0.0f;
    float kelv = static_cast<float>((clip_wb_kelvin >= 2000U && clip_wb_kelvin <= 12000U) ? clip_wb_kelvin : 5500U);
    float tint = 0.0f;
    float hlr  = 1.0f;
    bool  as_shot = true;
    uint32_t target_iso = 0U;
    float contrast = 0.0f;
    float saturation = 0.0f;

    if (settings && settings->magic == kPrefsMagicSRWP) {
        if (settings->color_space == 1U)      cm = COLOR_REC709_SCENE;
        else if (settings->color_space == 2U) cm = COLOR_SLOG3_SGAMUT3_CINE;
        else if (settings->color_space == 3U) cm = COLOR_LINEAR_REC709;
        else if (settings->color_space == 4U) cm = COLOR_REC709_STD;
        ev      = std::clamp(settings->exposure_ev, -6.0f, 6.0f);
        kelv    = std::clamp(settings->wb_kelvin, 2000.0f, 12000.0f);
        tint    = std::clamp(settings->wb_tint, -100.0f, 100.0f);
        hlr     = std::clamp(settings->highlight_recovery, 0.0f, 1.0f);
        as_shot = (settings->use_as_shot_wb != 0U);
        if (settings->version >= 2U) {
            target_iso = (settings->target_iso >= 50U && settings->target_iso <= 409600U) ? settings->target_iso : 0U;
            contrast   = std::isfinite(settings->contrast) ? std::clamp(settings->contrast, -100.0f, 100.0f) : 0.0f;
            saturation = std::isfinite(settings->saturation) ? std::clamp(settings->saturation, -100.0f, 100.0f) : 0.0f;
        }
    }
    if (force_linear_709) cm = COLOR_LINEAR_REC709;
    out_color_mode = cm;
    if (out_contrast)   *out_contrast   = contrast;
    if (out_saturation) *out_saturation = saturation;

    float base_k = static_cast<float>((clip_wb_kelvin >= 2000U && clip_wb_kelvin <= 12000U) ? clip_wb_kelvin : 5500U);
    float target_k = as_shot ? base_k : kelv;
    float eff_tint = as_shot ? 0.0f : tint;
    float rg = 1.0f, gg = 1.0f, bg = 1.0f;
    if (wb_premultiplied) {
        compute_camlv_wb_gains(target_k, eff_tint, rg, gg, bg);
    } else {
        float tint_g = std::exp2(-eff_tint / 300.0f);
        compute_wb_gains(target_k, rg, gg, bg);
        rg /= tint_g;
        bg /= tint_g;
    }

    float base_iso = static_cast<float>((clip_iso >= 50U && clip_iso <= 409600U) ? clip_iso : 800U);
    float iso_gain = (target_iso >= 50U) ? (static_cast<float>(target_iso) / base_iso) : 1.0f;
    // Real Sony A7S III CAMLV hardware buffers (wb_premultiplied == true) carry +1.85 EV (3.60x) Base-ISO highlight headroom
    float sensor_headroom = wb_premultiplied ? kSonySensorBaseLinearScale : 1.0f;

    out_rg          = rg;
    out_gg          = gg;
    out_bg          = bg;
    out_exp_gain    = sensor_headroom * iso_gain * std::exp2(ev);
    out_hl_recovery = hlr;

    if (cm == COLOR_SLOG3_SGAMUT3_CINE) {
        if (wb_premultiplied) {
            out_matrix[0] =  1.220f; out_matrix[1] = -0.170f; out_matrix[2] = -0.050f;
            out_matrix[3] = -0.090f; out_matrix[4] =  1.250f; out_matrix[5] = -0.160f;
            out_matrix[6] =  0.010f; out_matrix[7] = -0.240f; out_matrix[8] =  1.230f;
        } else {
            out_matrix[0] =  1.245f; out_matrix[1] = -0.195f; out_matrix[2] = -0.050f;
            out_matrix[3] = -0.105f; out_matrix[4] =  1.285f; out_matrix[5] = -0.180f;
            out_matrix[6] =  0.015f; out_matrix[7] = -0.265f; out_matrix[8] =  1.250f;
        }
    } else if (wb_premultiplied) {
        // Calibrated post-WB Sony IMX510 -> Rec.709 / S-Cinetone matrix (rows sum strictly to 1.000)
        out_matrix[0] =  1.620f; out_matrix[1] = -0.480f; out_matrix[2] = -0.140f;
        out_matrix[3] = -0.175f; out_matrix[4] =  1.435f; out_matrix[5] = -0.260f;
        out_matrix[6] = -0.015f; out_matrix[7] = -0.415f; out_matrix[8] =  1.430f;
    } else {
        out_matrix[0] =  1.718f; out_matrix[1] = -0.562f; out_matrix[2] = -0.155f;
        out_matrix[3] = -0.186f; out_matrix[4] =  1.610f; out_matrix[5] = -0.424f;
        out_matrix[6] =  0.001f; out_matrix[7] = -0.460f; out_matrix[8] =  1.459f;
    }
}

static inline float linear_to_slog3(float x) {
    if (x >= 0.01125000f) {
        return (420.0f + std::log10((x + 0.01f) / (0.18f + 0.01f)) * 261.5f) / 1023.0f;
    }
    return (x * (171.2102946929f - 95.0f) / 0.01125000f + 95.0f) / 1023.0f;
}

static inline float slog3_to_linear(float y) {
    float cv = y * 1023.0f;
    if (cv >= 171.2102946929f) {
        return std::pow(10.0f, (cv - 420.0f) / 261.5f) * (0.18f + 0.01f) - 0.01f;
    }
    return (cv - 95.0f) * 0.01125000f / (171.2102946929f - 95.0f);
}

// Sony S-Cinetone inspired Filmic Rec.709 OETF: natural skin/midtone contrast + smooth +2.6 EV highlight roll-off
static inline float linear_to_scinetone(float x) {
    if (x <= 0.0f) return 0.0f;
    float compressed = (x * (1.0f + 0.14f * x)) / (1.0f + 0.86f * x);
    float g = (compressed < 0.0180539685f) ? (4.5f * compressed)
                                           : (1.0992968268f * std::pow(compressed, 0.45f) - 0.0992968268f);
    if (g <= 1.0f) {
        return g * g * (3.0f - 2.0f * g) * 0.20f + g * 0.80f;
    }
    return g;
}

static inline float linear_to_rec709_soft(float x) {
    if (x <= 0.0f) return 0.0f;
    float xs = (x <= 0.80f) ? x : (0.80f + 0.40f * std::log1pf((x - 0.80f) / 0.40f));
    if (xs < 0.0180539685f) return 4.5f * xs;
    return 1.0992968268f * std::pow(xs, 0.45f) - 0.0992968268f;
}

static inline void apply_grade_contrast_sat(float &r, float &g, float &b, float contrast, float saturation, float pivot) {
    if (std::fabs(contrast) > 0.05f) {
        float c_gain = std::exp2(contrast / 100.0f);
        auto cp = [c_gain, pivot](float v) -> float {
            if (v <= 0.0f) return v;
            return pivot * std::pow(std::max(1e-6f, v / pivot), c_gain);
        };
        r = cp(r); g = cp(g); b = cp(b);
    }
    if (std::fabs(saturation) > 0.05f) {
        float s_gain = std::max(0.0f, 1.0f + saturation / 100.0f);
        float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        r = luma + (r - luma) * s_gain;
        g = luma + (g - luma) * s_gain;
        b = luma + (b - luma) * s_gain;
    }
}

// Render decoded 16-bit RGGB Bayer into Premiere Pro BGRA_4444_32f or BGRA_4444_8u with arbitrary output size
static inline void debayer_to_bgra(
    const uint16_t *bayer,
    uint32_t src_stride,
    uint32_t act_w,
    uint32_t act_h,
    uint32_t black_level,
    uint32_t white_level,
    uint32_t wb_kelvin,
    ColorOutputMode color_mode,
    uint8_t *dst_base,
    int32_t dst_row_bytes,
    uint32_t dst_w,
    uint32_t dst_h,
    bool is_float32,
    bool bottom_up,
    bool wb_premultiplied = false,
    const RawDecodeSettings *settings = nullptr,
    bool force_linear_709 = false,
    uint32_t clip_iso = 800U)
{
    if (dst_w == 0 || dst_h == 0 || act_w < 4 || act_h < 4) return;

    float inv_range = 1.0f / std::max(1.0f, static_cast<float>(white_level) - static_cast<float>(black_level));
    float blk = static_cast<float>(black_level);
    ColorOutputMode eff_cmode = color_mode;
    float rg = 1.0f, gg = 1.0f, bg = 1.0f, exp_gain = 1.0f, hl_rec = 0.0f, contrast = 0.0f, saturation = 0.0f;
    float mtx[9];
    resolve_raw_color_params(wb_kelvin, wb_premultiplied, color_mode, force_linear_709, settings,
                             eff_cmode, rg, gg, bg, exp_gain, hl_rec, mtx, clip_iso, &contrast, &saturation);
    const float m00 = mtx[0], m01 = mtx[1], m02 = mtx[2];
    const float m10 = mtx[3], m11 = mtx[4], m12 = mtx[5];
    const float m20 = mtx[6], m21 = mtx[7], m22 = mtx[8];
    std::shared_ptr<const CubeLut3D> lut3d = get_cached_cube_lut(settings);
    const float lut_mix = (lut3d && settings) ? std::clamp(settings->lut_intensity, 0.0f, 1.0f) : 0.0f;

    auto clamp_x = [act_w](int x) -> int {
        if (x < 0) return -x;
        if (x >= static_cast<int>(act_w)) return 2 * static_cast<int>(act_w) - 2 - x;
        return x;
    };
    auto clamp_y = [act_h](int y) -> int {
        if (y < 0) return -y;
        if (y >= static_cast<int>(act_h)) return 2 * static_cast<int>(act_h) - 2 - y;
        return y;
    };
    auto sample = [&](int x, int y) -> float {
        int cx = clamp_x(x);
        int cy = clamp_y(y);
        // Keep signed excursions around black_level through demosaic so unequal-variance RGB read noise is never rectified purple
        return (static_cast<float>(bayer[static_cast<size_t>(cy) * src_stride + cx]) - blk) * inv_range;
    };

    bool full_res = (dst_w == act_w && dst_h == act_h);
    bool quarter_aa = (!full_res && (dst_w * 3U <= act_w) && (dst_h * 3U <= act_h));

    auto process_row = [&](uint32_t dy) {
        uint32_t out_row = bottom_up ? (dst_h - 1U - dy) : dy;
        uint8_t *row_ptr = dst_base + static_cast<int64_t>(out_row) * dst_row_bytes;
        float *row_f32 = reinterpret_cast<float *>(row_ptr);

        int sy = full_res ? static_cast<int>(dy)
                          : static_cast<int>((static_cast<uint64_t>(dy) * act_h) / dst_h);
        if (sy >= static_cast<int>(act_h)) sy = static_cast<int>(act_h) - 1;

        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            float r_raw = 0.0f, g_raw = 0.0f, b_raw = 0.0f;

            if (full_res) {
                // Malvar-He-Cutler 5x5 gradient-corrected linear demosaicing (RGGB)
                int x = static_cast<int>(dx);
                int y = sy;
                float c  = sample(x, y);
                float n1 = sample(x, y - 1), s1 = sample(x, y + 1);
                float w1 = sample(x - 1, y), e1 = sample(x + 1, y);
                float n2 = sample(x, y - 2), s2 = sample(x, y + 2);
                float w2 = sample(x - 2, y), e2 = sample(x + 2, y);
                float nw = sample(x - 1, y - 1), ne = sample(x + 1, y - 1);
                float sw = sample(x - 1, y + 1), se = sample(x + 1, y + 1);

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
                // Fast clean RGGB superpixel box-debayer (with 4x4 2x2-quad anti-aliasing for 1/4 & preview scales)
                int sx0 = static_cast<int>((static_cast<uint64_t>(dx) * act_w) / dst_w) & ~1;
                int sy0 = sy & ~1;
                if (sx0 + 1 >= static_cast<int>(act_w)) sx0 = static_cast<int>(act_w) - 2;
                if (sy0 + 1 >= static_cast<int>(act_h)) sy0 = static_cast<int>(act_h) - 2;
                if (quarter_aa) {
                    int sx1 = std::min(sx0 + 2, static_cast<int>(act_w) - 2);
                    int sy1 = std::min(sy0 + 2, static_cast<int>(act_h) - 2);
                    r_raw = 0.25f * (sample(sx0, sy0) + sample(sx1, sy0) + sample(sx0, sy1) + sample(sx1, sy1));
                    g_raw = 0.125f * (sample(sx0 + 1, sy0) + sample(sx0, sy0 + 1) +
                                      sample(sx1 + 1, sy0) + sample(sx1, sy0 + 1) +
                                      sample(sx0 + 1, sy1) + sample(sx0, sy1 + 1) +
                                      sample(sx1 + 1, sy1) + sample(sx1, sy1 + 1));
                    b_raw = 0.25f * (sample(sx0 + 1, sy0 + 1) + sample(sx1 + 1, sy0 + 1) +
                                     sample(sx0 + 1, sy1 + 1) + sample(sx1 + 1, sy1 + 1));
                } else {
                    r_raw = sample(sx0, sy0);
                    g_raw = 0.5f * (sample(sx0 + 1, sy0) + sample(sx0, sy0 + 1));
                    b_raw = sample(sx0 + 1, sy0 + 1);
                }
            }

            float r_lin = r_raw * rg;
            float g_lin = g_raw * gg;
            float b_lin = b_raw * bg;

            // Deep-shadow chroma noise damping (keeps true black shadows neutral without purple/green read-noise speckle)
            float raw_lum = 0.25f * r_lin + 0.60f * g_lin + 0.15f * b_lin;
            if (raw_lum < 0.0040f) {
                float cw = std::clamp((raw_lum - 0.0004f) * (1.0f / 0.0036f), 0.0f, 1.0f);
                cw = cw * cw * (3.0f - 2.0f * cw);
                r_lin = raw_lum + (r_lin - raw_lum) * cw;
                g_lin = raw_lum + (g_lin - raw_lum) * cw;
                b_lin = raw_lum + (b_lin - raw_lum) * cw;
            }

            // Channel-correlated highlight recovery (eliminates magenta/cyan cast on clipped sensor channels)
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

            float r = m00 * r_lin + m01 * g_lin + m02 * b_lin;
            float g = m10 * r_lin + m11 * g_lin + m12 * b_lin;
            float b = m20 * r_lin + m21 * g_lin + m22 * b_lin;

            apply_grade_contrast_sat(r, g, b, contrast, saturation, 0.18f);

            if (eff_cmode == COLOR_SLOG3_SGAMUT3_CINE) {
                r = linear_to_slog3(std::max(0.0f, r));
                g = linear_to_slog3(std::max(0.0f, g));
                b = linear_to_slog3(std::max(0.0f, b));
            } else if (eff_cmode == COLOR_REC709_SCENE) {
                r = wb_premultiplied ? linear_to_scinetone(r) : linear_to_rec709_soft(r);
                g = wb_premultiplied ? linear_to_scinetone(g) : linear_to_rec709_soft(g);
                b = wb_premultiplied ? linear_to_scinetone(b) : linear_to_rec709_soft(b);
            } else if (eff_cmode == COLOR_REC709_STD) {
                r = linear_to_rec709_soft(r);
                g = linear_to_rec709_soft(g);
                b = linear_to_rec709_soft(b);
            } else {
                r = std::max(0.0f, r);
                g = std::max(0.0f, g);
                b = std::max(0.0f, b);
            }

            if (lut3d && lut_mix > 0.0f) {
                lut3d->sample_trilinear(r, g, b, lut_mix, r, g, b);
            }

            if (is_float32) {
                row_f32[dx * 4 + 0] = b;
                row_f32[dx * 4 + 1] = g;
                row_f32[dx * 4 + 2] = r;
                row_f32[dx * 4 + 3] = 1.0f;
            } else {
                auto to_u8 = [](float v) -> uint8_t {
                    int iv = static_cast<int>(v * 255.0f + 0.5f);
                    if (iv < 0) return 0;
                    if (iv > 255) return 255;
                    return static_cast<uint8_t>(iv);
                };
                row_ptr[dx * 4 + 0] = to_u8(b);
                row_ptr[dx * 4 + 1] = to_u8(g);
                row_ptr[dx * 4 + 2] = to_u8(r);
                row_ptr[dx * 4 + 3] = 255U;
            }
        }
    };

#ifdef __APPLE__
    dispatch_apply(dst_h, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t dy) {
        process_row(static_cast<uint32_t>(dy));
    });
#else
    for (uint32_t dy = 0; dy < dst_h; ++dy) process_row(dy);
#endif
}

// Read planar 32-bit float audio channels from companion WAV
static inline bool read_wav_planar_f32(
    const WavInfo &wav,
    int64_t start_frame,
    int64_t num_frames,
    float **out_channels,
    uint32_t num_out_ch,
    int opt_open_fd = -1)
{
    if (!out_channels || num_frames <= 0 || num_out_ch == 0) return true;
    for (uint32_t c = 0; c < num_out_ch; ++c) {
        if (out_channels[c]) {
            std::memset(out_channels[c], 0, static_cast<size_t>(num_frames) * sizeof(float));
        }
    }
    if (!wav.valid || start_frame >= static_cast<int64_t>(wav.total_frames)) return true;

    int64_t skip_lead = 0;
    if (start_frame < 0) {
        skip_lead = -start_frame;
        start_frame = 0;
    }
    int64_t avail = static_cast<int64_t>(wav.total_frames) - start_frame;
    int64_t to_read = std::min<int64_t>(num_frames - skip_lead, avail);
    if (to_read <= 0) return true;

    const bool owns_fd = (opt_open_fd < 0);
    int fd = owns_fd ? ::open(wav.path.c_str(), O_RDONLY) : opt_open_fd;
    if (fd < 0) return false;

    size_t raw_bytes = static_cast<size_t>(to_read) * wav.block_align;
    std::vector<uint8_t> tmp(raw_bytes);
    uint64_t byte_off = wav.data_offset + static_cast<uint64_t>(start_frame) * wav.block_align;
    bool ok = pread_exact(fd, tmp.data(), raw_bytes, byte_off);
    if (owns_fd) ::close(fd);
    if (!ok) return false;

    uint32_t ch_lim = std::min<uint32_t>(num_out_ch, wav.channels);
    uint32_t bytes_per_sample = wav.bits_per_sample / 8U;

    for (int64_t i = 0; i < to_read; ++i) {
        const uint8_t *frame_p = tmp.data() + static_cast<size_t>(i) * wav.block_align;
        for (uint32_t c = 0; c < ch_lim; ++c) {
            if (!out_channels[c]) continue;
            const uint8_t *sp = frame_p + c * bytes_per_sample;
            float s = 0.0f;
            if (wav.format_tag == 3U && wav.bits_per_sample == 32U) {
                std::memcpy(&s, sp, sizeof(float));
            } else if (wav.bits_per_sample == 16U) {
                int16_t v;
                std::memcpy(&v, sp, sizeof(v));
                s = static_cast<float>(v) * (1.0f / 32768.0f);
            } else if (wav.bits_per_sample == 24U) {
                uint32_t u = (static_cast<uint32_t>(sp[0]) << 8) |
                             (static_cast<uint32_t>(sp[1]) << 16) |
                             (static_cast<uint32_t>(sp[2]) << 24);
                s = static_cast<float>(static_cast<int32_t>(u) >> 8) * (1.0f / 8388608.0f);
            } else if (wav.bits_per_sample == 32U) {
                int32_t v = rd_i32(sp);
                s = static_cast<float>(static_cast<double>(v) * (1.0 / 2147483648.0));
            }
            out_channels[c][skip_lead + i] = s;
        }
    }
    return true;
}

// Read planar 32-bit float audio channels from companion Sony XAVC .MP4 ('twos' / 'sowt' / 'in24' / 'lpcm')
static inline bool read_mp4_planar_f32(
    const Mp4AudioInfo &mp4,
    int64_t start_frame,
    int64_t num_frames,
    float **out_channels,
    uint32_t num_out_ch,
    int opt_open_fd = -1)
{
    if (!out_channels || num_frames <= 0 || num_out_ch == 0) return true;
    for (uint32_t c = 0; c < num_out_ch; ++c) {
        if (out_channels[c]) {
            std::memset(out_channels[c], 0, static_cast<size_t>(num_frames) * sizeof(float));
        }
    }
    if (!mp4.valid || start_frame >= static_cast<int64_t>(mp4.total_frames)) return true;

    int64_t skip_lead = 0;
    if (start_frame < 0) {
        skip_lead = -start_frame;
        start_frame = 0;
    }
    int64_t avail = static_cast<int64_t>(mp4.total_frames) - start_frame;
    int64_t to_read = std::min<int64_t>(num_frames - skip_lead, avail);
    if (to_read <= 0) return true;

    const bool owns_fd = (opt_open_fd < 0);
    int fd = owns_fd ? ::open(mp4.path.c_str(), O_RDONLY) : opt_open_fd;
    if (fd < 0) return false;

    uint64_t cur_pos = static_cast<uint64_t>(start_frame);
    uint64_t end_pos = cur_pos + static_cast<uint64_t>(to_read);
    auto it = std::upper_bound(
        mp4.chunks.begin(), mp4.chunks.end(), cur_pos,
        [](uint64_t target, const Mp4PcmChunk &c) {
            return target < (c.start_frame + c.frame_count);
        });

    uint32_t ch_lim = std::min<uint32_t>(num_out_ch, mp4.channels);
    uint32_t bps_bytes = mp4.bits_per_sample / 8U;
    std::vector<uint8_t> tmp;
    int64_t dst_cursor = skip_lead;

    for (; it != mp4.chunks.end() && cur_pos < end_pos; ++it) {
        uint64_t c_start = it->start_frame;
        uint64_t c_end   = c_start + it->frame_count;
        if (cur_pos >= c_end) continue;
        if (c_start > cur_pos) {
            uint64_t gap = std::min<uint64_t>(c_start - cur_pos, end_pos - cur_pos);
            dst_cursor += static_cast<int64_t>(gap);
            cur_pos += gap;
            if (cur_pos >= end_pos) break;
        }
        uint64_t sub_off = cur_pos - c_start;
        uint64_t sub_cnt = std::min<uint64_t>(c_end - cur_pos, end_pos - cur_pos);
        size_t sub_bytes = static_cast<size_t>(sub_cnt) * mp4.block_align;
        tmp.resize(sub_bytes);
        if (!pread_exact(fd, tmp.data(), sub_bytes, it->file_offset + sub_off * mp4.block_align)) {
            if (owns_fd) ::close(fd);
            return false;
        }
        for (uint64_t i = 0; i < sub_cnt; ++i) {
            const uint8_t *fp = tmp.data() + static_cast<size_t>(i) * mp4.block_align;
            for (uint32_t c = 0; c < ch_lim; ++c) {
                if (!out_channels[c]) continue;
                const uint8_t *sp = fp + c * bps_bytes;
                float s = 0.0f;
                if (mp4.bits_per_sample == 16U) {
                    int16_t v = mp4.big_endian
                        ? static_cast<int16_t>((static_cast<uint16_t>(sp[0]) << 8) | sp[1])
                        : static_cast<int16_t>((static_cast<uint16_t>(sp[1]) << 8) | sp[0]);
                    s = static_cast<float>(v) * (1.0f / 32768.0f);
                } else if (mp4.bits_per_sample == 24U) {
                    uint32_t u = mp4.big_endian
                        ? ((static_cast<uint32_t>(sp[0]) << 24) | (static_cast<uint32_t>(sp[1]) << 16) | (static_cast<uint32_t>(sp[2]) << 8))
                        : ((static_cast<uint32_t>(sp[2]) << 24) | (static_cast<uint32_t>(sp[1]) << 16) | (static_cast<uint32_t>(sp[0]) << 8));
                    s = static_cast<float>(static_cast<int32_t>(u) >> 8) * (1.0f / 8388608.0f);
                }
                out_channels[c][dst_cursor + static_cast<int64_t>(i)] = s;
            }
        }
        dst_cursor += static_cast<int64_t>(sub_cnt);
        cur_pos += sub_cnt;
    }
    if (owns_fd) ::close(fd);
    return true;
}

// Unified planar 32-bit float audio reader: reads embedded unlimited AUD3 stream inside .SRAW first,
// or falls back seamlessly to companion Broadcast .WAV or simultaneously recorded Sony XAVC .MP4
static inline bool read_clip_audio_planar_f32(
    int sraw_fd,
    const ClipInfo &clip,
    int64_t start_frame,
    int64_t num_frames,
    float **out_channels,
    uint32_t num_out_ch,
    int opt_companion_fd = -1)
{
    if (!clip.has_embedded_audio()) {
        if (clip.wav.valid) {
            return read_wav_planar_f32(clip.wav, start_frame, num_frames, out_channels, num_out_ch, opt_companion_fd);
        }
        return read_mp4_planar_f32(clip.mp4_aud, start_frame, num_frames, out_channels, num_out_ch, opt_companion_fd);
    }
    if (!out_channels || num_frames <= 0 || num_out_ch == 0) return true;
    for (uint32_t c = 0; c < num_out_ch; ++c) {
        if (out_channels[c]) {
            std::memset(out_channels[c], 0, static_cast<size_t>(num_frames) * sizeof(float));
        }
    }
    if (sraw_fd < 0 || start_frame >= static_cast<int64_t>(clip.aud_synced_frames)) return true;

    int64_t skip_lead = 0;
    if (start_frame < 0) {
        skip_lead = -start_frame;
        start_frame = 0;
    }
    int64_t avail = static_cast<int64_t>(clip.aud_synced_frames) - start_frame;
    int64_t to_read = std::min<int64_t>(num_frames - skip_lead, avail);
    if (to_read <= 0) return true;

    uint16_t ch = clip.effective_audio_channels();
    uint16_t bps = clip.audio_bits ? clip.audio_bits : 16U;
    uint32_t bytes_per_sample = bps / 8U;
    uint32_t blk = ch * bytes_per_sample;
    if (blk == 0) return false;

    uint64_t trim_frames = clip.aud_trim_lead_bytes / blk;
    uint64_t raw_pos = trim_frames + static_cast<uint64_t>(start_frame);
    uint64_t raw_end = raw_pos + static_cast<uint64_t>(to_read);

    // Binary search first AudioChunkEntry whose end > raw_pos
    auto it = std::upper_bound(
        clip.aud_chunks.begin(), clip.aud_chunks.end(), raw_pos,
        [blk](uint64_t target, const AudioChunkEntry &e) {
            return target < (e.raw_start_frame + e.pcm_bytes / blk);
        });

    uint32_t ch_lim = std::min<uint32_t>(num_out_ch, ch);
    std::vector<uint8_t> tmp;
    int64_t dst_cursor = skip_lead;

    for (; it != clip.aud_chunks.end() && raw_pos < raw_end; ++it) {
        uint64_t c_start = it->raw_start_frame;
        uint64_t c_frames = it->pcm_bytes / blk;
        uint64_t c_end = c_start + c_frames;
        if (raw_pos >= c_end) continue;
        if (c_start > raw_pos) {
            uint64_t gap = std::min<uint64_t>(c_start - raw_pos, raw_end - raw_pos);
            dst_cursor += static_cast<int64_t>(gap);
            raw_pos += gap;
            if (raw_pos >= raw_end) break;
        }
        uint64_t sub_off = raw_pos - c_start;
        uint64_t sub_cnt = std::min<uint64_t>(c_end - raw_pos, raw_end - raw_pos);
        size_t sub_bytes = static_cast<size_t>(sub_cnt) * blk;
        tmp.resize(sub_bytes);
        if (!pread_exact(sraw_fd, tmp.data(), sub_bytes, it->pcm_file_offset + sub_off * blk)) {
            return false;
        }
        for (uint64_t i = 0; i < sub_cnt; ++i) {
            const uint8_t *fp = tmp.data() + static_cast<size_t>(i) * blk;
            for (uint32_t c = 0; c < ch_lim; ++c) {
                if (!out_channels[c]) continue;
                int16_t v = 0;
                std::memcpy(&v, fp + c * bytes_per_sample, sizeof(int16_t));
                out_channels[c][dst_cursor + static_cast<int64_t>(i)] = static_cast<float>(v) * (1.0f / 32768.0f);
            }
        }
        dst_cursor += static_cast<int64_t>(sub_cnt);
        raw_pos += sub_cnt;
    }
    return true;
}

// Extract full sample-synced EBU Tech 3285 Broadcast .WAV from embedded AUD3 stream (or companion .WAV)
static inline bool extract_clip_bwf_wav(
    int sraw_fd,
    const ClipInfo &clip,
    const std::string &out_wav_path)
{
    if (!clip.has_any_audio()) return false;
    uint32_t sr = clip.effective_audio_sr();
    uint16_t ch = clip.effective_audio_channels();
    uint64_t total_frames = clip.effective_audio_frames();
    if (total_frames == 0 || ch == 0) return false;

    uint64_t pcm_bytes64 = total_frames * ch * 2ULL;
    uint32_t pcm_bytes = (pcm_bytes64 > 0xFFFFF000ULL) ? 0xFFFFF000U : static_cast<uint32_t>(pcm_bytes64);

    int out_fd = ::open(out_wav_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) return false;

    auto write_all = [](int fd, const void *buf, size_t n) -> bool {
        const uint8_t *p = static_cast<const uint8_t *>(buf);
        size_t done = 0;
        while (done < n) {
            ssize_t w = ::write(fd, p + done, n - done);
            if (w <= 0) return false;
            done += static_cast<size_t>(w);
        }
        return true;
    };

    uint8_t hdr[4096];
    std::memset(hdr, 0, sizeof(hdr));
    std::memcpy(hdr + 0, "RIFF", 4);
    wr_u32(hdr + 4, pcm_bytes + (4096U - 8U));
    std::memcpy(hdr + 8, "WAVE", 4);
    std::memcpy(hdr + 12, "fmt ", 4);
    wr_u32(hdr + 16, 16U);
    wr_u16(hdr + 20, 1U);
    wr_u16(hdr + 22, ch);
    wr_u32(hdr + 24, sr);
    wr_u32(hdr + 28, sr * ch * 2U);
    wr_u16(hdr + 32, static_cast<uint16_t>(ch * 2U));
    wr_u16(hdr + 34, 16U);

    std::memcpy(hdr + 36, "bext", 4);
    wr_u32(hdr + 40, 602U);
    uint8_t *bext = hdr + 44;
    std::memcpy(bext + 0, "SONY ILCE-7SM3 12-BIT SRAW AUDIO", 32);
    std::memcpy(bext + 256, "SONY ILCE-7SM3", 14);
    if (std::strlen(clip.datetime_str) >= 19) {
        std::memcpy(bext + 320, clip.datetime_str, 10);
        std::memcpy(bext + 330, clip.datetime_str + 11, 8);
    }
    std::memcpy(bext + 338, &clip.bext_time_ref, sizeof(uint64_t));
    wr_u16(bext + 346, 1U);

    std::memcpy(hdr + 646, "JUNK", 4);
    wr_u32(hdr + 650, 3434U);
    std::memcpy(hdr + 4088, "data", 4);
    wr_u32(hdr + 4092, pcm_bytes);

    if (!write_all(out_fd, hdr, sizeof(hdr))) {
        ::close(out_fd);
        return false;
    }

    const int64_t kBlockFrames = 65536;
    std::vector<std::vector<float>> ch_bufs(ch, std::vector<float>(kBlockFrames));
    std::vector<float *> ch_ptrs(ch);
    for (uint16_t c = 0; c < ch; ++c) ch_ptrs[c] = ch_bufs[c].data();
    std::vector<int16_t> pcm_out(static_cast<size_t>(kBlockFrames) * ch);

    uint64_t frames_to_write = pcm_bytes / (ch * 2U);
    uint64_t pos = 0;
    while (pos < frames_to_write) {
        int64_t cnt = static_cast<int64_t>(std::min<uint64_t>(kBlockFrames, frames_to_write - pos));
        if (!read_clip_audio_planar_f32(sraw_fd, clip, static_cast<int64_t>(pos), cnt, ch_ptrs.data(), ch)) {
            ::close(out_fd);
            return false;
        }
        for (int64_t i = 0; i < cnt; ++i) {
            for (uint16_t c = 0; c < ch; ++c) {
                float s = std::clamp(ch_bufs[c][static_cast<size_t>(i)] * 32768.0f, -32768.0f, 32767.0f);
                pcm_out[static_cast<size_t>(i) * ch + c] = static_cast<int16_t>(std::lrintf(s));
            }
        }
        if (!write_all(out_fd, pcm_out.data(), static_cast<size_t>(cnt) * ch * sizeof(int16_t))) {
            ::close(out_fd);
            return false;
        }
        pos += static_cast<uint64_t>(cnt);
    }

    ::close(out_fd);
    return true;
}

// ---------- Lossless Adobe DNG 1.4 / CinemaDNG Uncompressed 16-bit RGGB Bayer Writer ----------

static inline void compute_sony_dng_neutral_from_kelvin_tint(
    float kelvin,
    float tint,
    float out_neutral[3])
{
    // Sony ILCE-7SM3 dual-illuminant ColorMatrix1 (StdA 2856K) & ColorMatrix2 (D65 6504K)
    static constexpr double kCM1[3][3] = {
        { 0.5991, -0.1456, -0.0455 },
        {-0.4764,  1.2135,  0.2980 },
        {-0.0707,  0.1425,  0.6701 }
    };
    static constexpr double kCM2[3][3] = {
        { 0.6722, -0.1825, -0.0778 },
        {-0.1954,  1.0485,  0.1682 },
        {-0.0124,  0.1658,  0.6985 }
    };

    auto temp_to_xy = [](double T, double &ox, double &oy) {
        T = std::clamp(T, 2000.0, 12000.0);
        if (T < 4000.0) {
            ox = -0.2661239e9 / (T * T * T) - 0.2343580e6 / (T * T) + 0.8776956e3 / T + 0.179910;
        } else if (T <= 7000.0) {
            ox = -3.0258469e9 / (T * T * T) + 2.1070379e6 / (T * T) + 0.2226347e3 / T + 0.240390;
        } else {
            ox = -2.0064000e9 / (T * T * T) + 1.9018000e6 / (T * T) + 0.2474800e3 / T + 0.237040;
        }
        if (T < 2222.0) {
            oy = -1.1063814 * (ox * ox * ox) - 1.34811020 * (ox * ox) + 2.18555832 * ox - 0.20219683;
        } else if (T < 4000.0) {
            oy = -0.9549476 * (ox * ox * ox) - 1.37418593 * (ox * ox) + 2.09137015 * ox - 0.16748867;
        } else {
            oy =  3.0817580 * (ox * ox * ox) - 5.87338670 * (ox * ox) + 3.75112997 * ox - 0.37001483;
        }
    };
    auto xy_to_uv = [](double x, double y, double &u, double &v) {
        double d = std::max(1e-9, -2.0 * x + 12.0 * y + 3.0);
        u = (4.0 * x) / d;
        v = (6.0 * y) / d;
    };
    auto uv_to_xy = [](double u, double v, double &x, double &y) {
        double d = std::max(1e-9, 2.0 * u - 8.0 * v + 4.0);
        x = (3.0 * u) / d;
        y = (2.0 * v) / d;
    };

    double T = std::clamp(static_cast<double>(kelvin), 2000.0, 12000.0);
    double x = 0.3127, y = 0.3290;
    temp_to_xy(T, x, y);

    // Apply DNG CIE 1960 UV tint offset perpendicular to the Planckian/daylight locus when tint != 0
    double clamped_tint = std::clamp(static_cast<double>(tint), -100.0, 100.0);
    if (std::fabs(clamped_tint) > 0.05) {
        double xm, ym, xp, yp, u0, v0, um, vm, up, vp;
        temp_to_xy(std::max(1950.0, T - 50.0), xm, ym);
        temp_to_xy(std::min(12500.0, T + 50.0), xp, yp);
        xy_to_uv(x, y, u0, v0);
        xy_to_uv(xm, ym, um, vm);
        xy_to_uv(xp, yp, up, vp);
        double du = up - um, dv = vp - vm;
        double nrm = std::hypot(du, dv);
        if (nrm > 1e-9) {
            // DNG convention: positive Tint (Magenta) shifts toward negative normal (-dv, +du) / 3000
            double delta = -clamped_tint / 3000.0;
            double nu = -dv / nrm;
            double nv =  du / nrm;
            uv_to_xy(u0 + nu * delta, v0 + nv * delta, x, y);
        }
    }

    y = std::max(0.02, y);
    const double xyz[3] = { x / y, 1.0, std::max(0.01, (1.0 - x - y) / y) };
    const double m1 = 1.0 / 2856.0, m2 = 1.0 / 6504.0;
    const double w  = std::clamp((1.0 / T - m2) / (m1 - m2), 0.0, 1.0);

    double cam[3] = {0.0, 0.0, 0.0};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            double cm_rc = w * kCM1[r][c] + (1.0 - w) * kCM2[r][c];
            cam[r] += cm_rc * xyz[c];
        }
    }
    double g = std::max(0.05, cam[1]);
    out_neutral[0] = static_cast<float>(std::clamp(cam[0] / g, 0.08, 4.00));
    out_neutral[1] = 1.0f;
    out_neutral[2] = static_cast<float>(std::clamp(cam[2] / g, 0.08, 4.00));
}

static inline bool write_cinemadng_frame(
    const uint16_t *bayer,
    uint32_t src_stride,
    const ClipInfo &clip,
    uint32_t frame_index,
    const RawDecodeSettings *settings,
    const std::string &dng_path)
{
    uint32_t w = clip.active_w ? clip.active_w : clip.width;
    uint32_t h = clip.active_h ? clip.active_h : clip.height;
    if (!bayer || w < 4 || h < 4 || src_stride < w) return false;

    struct IfdEntry {
        uint16_t tag;
        uint16_t type;
        uint32_t count;
        uint32_t val_off;
    };
    struct PendingBlob {
        uint16_t tag;
        uint16_t type;
        uint32_t count;
        std::vector<uint8_t> bytes;
    };

    auto push_u16 = [](std::vector<PendingBlob> &dst, uint16_t tag, uint16_t v) {
        dst.push_back({tag, 3U, 1U, {static_cast<uint8_t>(v & 0xFFU), static_cast<uint8_t>(v >> 8)}});
    };
    auto push_u16_2 = [](std::vector<PendingBlob> &dst, uint16_t tag, uint16_t a, uint16_t b) {
        dst.push_back({tag, 3U, 2U, {
            static_cast<uint8_t>(a & 0xFFU), static_cast<uint8_t>(a >> 8),
            static_cast<uint8_t>(b & 0xFFU), static_cast<uint8_t>(b >> 8)}});
    };
    auto push_u32 = [](std::vector<PendingBlob> &dst, uint16_t tag, uint32_t v) {
        uint8_t b[4]; wr_u32(b, v);
        dst.push_back({tag, 4U, 1U, {b[0], b[1], b[2], b[3]}});
    };
    auto push_bytes = [](std::vector<PendingBlob> &dst, uint16_t tag, uint16_t type, const std::vector<uint8_t> &v) {
        dst.push_back({tag, type, static_cast<uint32_t>(v.size()), v});
    };
    auto push_ascii = [](std::vector<PendingBlob> &dst, uint16_t tag, const std::string &s) {
        std::vector<uint8_t> v(s.begin(), s.end());
        v.push_back(0);
        dst.push_back({tag, 2U, static_cast<uint32_t>(v.size()), v});
    };
    auto push_urational = [](std::vector<PendingBlob> &dst, uint16_t tag, const std::vector<std::pair<uint32_t, uint32_t>> &vals) {
        std::vector<uint8_t> v(vals.size() * 8U);
        for (size_t i = 0; i < vals.size(); ++i) {
            wr_u32(v.data() + i * 8U + 0, vals[i].first);
            wr_u32(v.data() + i * 8U + 4, vals[i].second);
        }
        dst.push_back({tag, 5U, static_cast<uint32_t>(vals.size()), v});
    };
    auto push_srational = [](std::vector<PendingBlob> &dst, uint16_t tag, const std::vector<std::pair<int32_t, int32_t>> &vals) {
        std::vector<uint8_t> v(vals.size() * 8U);
        for (size_t i = 0; i < vals.size(); ++i) {
            wr_u32(v.data() + i * 8U + 0, static_cast<uint32_t>(vals[i].first));
            wr_u32(v.data() + i * 8U + 4, static_cast<uint32_t>(vals[i].second));
        }
        dst.push_back({tag, 10U, static_cast<uint32_t>(vals.size()), v});
    };

    const uint32_t strip_bytes = w * h * 2U;
    const bool wb_pre = ((clip.color_hint & 1U) != 0U);

    float shot_k = static_cast<float>((clip.wb_kelvin >= 1800U && clip.wb_kelvin <= 15000U) ? clip.wb_kelvin : 5500U);
    float shot_tint = static_cast<float>(clip.wb_tint_gm);
    float user_ev = 0.0f;
    uint32_t target_iso = 0U;
    if (settings && settings->magic == kPrefsMagicSRWP) {
        user_ev = std::clamp(settings->exposure_ev, -6.0f, 6.0f);
        if (settings->use_as_shot_wb == 0U) {
            shot_k    = std::clamp(settings->wb_kelvin, 2000.0f, 12000.0f);
            shot_tint = std::clamp(settings->wb_tint, -100.0f, 100.0f);
        }
        if (settings->version >= 2U && settings->target_iso >= 40U && settings->target_iso <= 409600U) {
            target_iso = settings->target_iso;
        }
    }

    float as_shot_neutral[3] = { 0.4587f, 1.0f, 0.6329f };
    float dng_scale_r = 1.0f, dng_scale_g = 1.0f, dng_scale_b = 1.0f;
    float unpremult_ev_comp = 0.0f;

    if (wb_pre) {
        // Invert Sony IMX510 CAMLV pre-WB into un-premultiplied dual-illuminant Sony ILCE-7SM3 DNG raw space
        // so DaVinci Resolve's Camera RAW tab reads the exact recorded Kelvin & Tint AND renders accurate color!
        compute_sony_dng_neutral_from_kelvin_tint(shot_k, shot_tint, as_shot_neutral);
        float rg_cam = 1.0f, gg_cam = 1.0f, bg_cam = 1.0f;
        compute_camlv_wb_gains(shot_k, shot_tint, rg_cam, gg_cam, bg_cam);
        dng_scale_r = rg_cam * as_shot_neutral[0];
        dng_scale_g = gg_cam * as_shot_neutral[1];
        dng_scale_b = bg_cam * as_shot_neutral[2];
        float max_s = std::max(1.0f, std::max(dng_scale_r, std::max(dng_scale_g, dng_scale_b)));
        dng_scale_r /= max_s;
        dng_scale_g /= max_s;
        dng_scale_b /= max_s;
        // Include CAMLV +1.85 EV Base-ISO highlight headroom + any normalization scale compensation
        unpremult_ev_comp = std::log2(kSonySensorBaseLinearScale * max_s);
    } else {
        ColorOutputMode dummy_cm;
        float rg = 1.0f, gg = 1.0f, bg = 1.0f, exp_gain = 1.0f, hl_rec = 1.0f, mtx[9];
        resolve_raw_color_params(clip.wb_kelvin, false, COLOR_REC709_SCENE, false, settings,
                                 dummy_cm, rg, gg, bg, exp_gain, hl_rec, mtx);
        as_shot_neutral[0] = 1.0f / std::max(0.05f, rg);
        as_shot_neutral[1] = 1.0f / std::max(0.05f, gg);
        as_shot_neutral[2] = 1.0f / std::max(0.05f, bg);
    }

    const uint32_t sensor_iso = (clip.iso >= 40U && clip.iso <= 512000U) ? clip.iso : 800U;
    const uint32_t rated_ei   = (target_iso >= 40U) ? target_iso : clip.effective_exposure_index();
    const uint32_t base_iso   = clip.effective_base_iso();
    const float iso_ev = (rated_ei != sensor_iso && sensor_iso > 0U)
        ? std::clamp(std::log2(static_cast<float>(rated_ei) / static_cast<float>(sensor_iso)), -6.0f, 6.0f)
        : 0.0f;
    const float total_baseline_ev = std::clamp(user_ev + iso_ev + unpremult_ev_comp, -10.0f, 10.0f);

    auto bcd_to_u32 = [](uint8_t b) -> uint32_t { return ((b >> 4) & 0xFU) * 10U + (b & 0xFU); };
    auto u32_to_bcd = [](uint32_t v) -> uint8_t { return static_cast<uint8_t>(((v / 10U) << 4) | (v % 10U)); };
    uint32_t nom_fps = std::max(1U, (clip.fps_num + clip.fps_den / 2U) / std::max(1U, clip.fps_den));
    if (nom_fps >= 100U) nom_fps /= 2U;
    uint32_t hh = bcd_to_u32(static_cast<uint8_t>((clip.tc_packed >> 24) & 0x3FU));
    uint32_t mm = bcd_to_u32(static_cast<uint8_t>((clip.tc_packed >> 16) & 0x7FU));
    uint32_t ss = bcd_to_u32(static_cast<uint8_t>((clip.tc_packed >> 8)  & 0x7FU));
    uint32_t ff = bcd_to_u32(static_cast<uint8_t>(clip.tc_packed & 0x3FU));
    uint64_t tot_f = (((static_cast<uint64_t>(hh) * 60ULL + mm) * 60ULL + ss) * nom_fps) + ff + frame_index;
    uint32_t o_ff = static_cast<uint32_t>(tot_f % nom_fps); tot_f /= nom_fps;
    uint32_t o_ss = static_cast<uint32_t>(tot_f % 60ULL);   tot_f /= 60ULL;
    uint32_t o_mm = static_cast<uint32_t>(tot_f % 60ULL);   tot_f /= 60ULL;
    uint32_t o_hh = static_cast<uint32_t>(tot_f % 24ULL);
    std::vector<uint8_t> tc8 = { u32_to_bcd(o_ff), u32_to_bcd(o_ss), u32_to_bcd(o_mm), u32_to_bcd(o_hh), 0, 0, 0, 0 };

    std::string exif_dt;
    if (clip.datetime_str[0]) {
        exif_dt = clip.datetime_str;
        if (exif_dt.size() >= 10U) { exif_dt[4] = ':'; exif_dt[7] = ':'; }
    }

    // ---------- 1. Build ExifIFD Sub-IFD (referenced by IFD0 Tag 0x8769 = 34665) ----------
    std::vector<PendingBlob> exif_blobs;
    if (clip.shutter_num > 0U && clip.shutter_den > 0U) {
        push_urational(exif_blobs, 33434U, {{clip.shutter_num, clip.shutter_den}}); // ExposureTime
        double sh_s = static_cast<double>(clip.shutter_num) / static_cast<double>(clip.shutter_den);
        if (sh_s > 0.0) {
            int32_t apex_tv = static_cast<int32_t>(std::lround(-std::log2(sh_s) * 1000.0));
            push_srational(exif_blobs, 37377U, {{apex_tv, 1000}}); // ShutterSpeedValue
        }
    }
    if (clip.f_number_x100 > 0U) {
        push_urational(exif_blobs, 33437U, {{clip.f_number_x100, 100U}}); // FNumber
        double fn = static_cast<double>(clip.f_number_x100) / 100.0;
        if (fn > 0.1) {
            uint32_t apex_av = static_cast<uint32_t>(std::max(0L, std::lround(2.0 * std::log2(fn) * 1000.0)));
            push_urational(exif_blobs, 37378U, {{apex_av, 1000U}}); // ApertureValue
        }
    }
    uint16_t exp_prog = (clip.ae_mode == 1U) ? 1U : (clip.ae_mode == 2U) ? 4U : (clip.ae_mode == 3U) ? 3U : 2U;
    push_u16(exif_blobs, 34850U, exp_prog); // ExposureProgram
    push_u16(exif_blobs, 34855U, static_cast<uint16_t>(std::min<uint32_t>(65535U, rated_ei))); // PhotographicSensitivity
    push_u16(exif_blobs, 34864U, 2U);       // SensitivityType = Recommended Exposure Index (REI)
    push_u32(exif_blobs, 34865U, base_iso); // StandardOutputSensitivity (Base ISO)
    push_u32(exif_blobs, 34866U, rated_ei); // RecommendedExposureIndex (EI / ISO)
    push_bytes(exif_blobs, 36864U, 7U, {'0', '2', '3', '1'}); // ExifVersion 2.31
    if (!exif_dt.empty()) {
        push_ascii(exif_blobs, 36867U, exif_dt); // DateTimeOriginal
    }
    push_srational(exif_blobs, 37380U, {{static_cast<int32_t>(clip.exp_comp_x100), 100}}); // ExposureBiasValue
    if (clip.focus_distance_mm > 0U) {
        push_urational(exif_blobs, 37382U, {{clip.focus_distance_mm, 1000U}}); // SubjectDistance (m)
    }
    if (clip.focal_length_x100 > 0U) {
        push_urational(exif_blobs, 37386U, {{clip.focal_length_x100, 100U}}); // FocalLength (mm)
    }
    push_u16(exif_blobs, 41987U, (clip.wb_mode == 0U) ? 0U : 1U); // WhiteBalance (0=Auto, 1=Manual)
    if (clip.focal_length_35mm_x100 > 0U) {
        push_u16(exif_blobs, 41989U, static_cast<uint16_t>((clip.focal_length_35mm_x100 + 50U) / 100U)); // FocalLengthIn35mmFilm
    }
    if (clip.focal_length_x100 > 0U) {
        uint32_t fn_spec = clip.f_number_x100 ? clip.f_number_x100 : 180U;
        push_urational(exif_blobs, 42034U, {
            {clip.focal_length_x100, 100U}, {clip.focal_length_x100, 100U},
            {fn_spec, 100U}, {fn_spec, 100U}
        }); // LensSpecification
    }
    if (clip.lens_model[0] != '\0') {
        push_ascii(exif_blobs, 42035U, "SONY");          // LensMake
        push_ascii(exif_blobs, 42036U, clip.lens_model); // LensModel
    }
    std::sort(exif_blobs.begin(), exif_blobs.end(), [](const PendingBlob &a, const PendingBlob &b) {
        return a.tag < b.tag;
    });

    // ---------- 2. Build Root IFD0 (TIFF / DNG 1.4 / CinemaDNG) ----------
    std::vector<PendingBlob> blobs;
    blobs.reserve(40);

    std::string gamma_lbl = clip.friendly_gamma_label();
    std::string prim_lbl  = clip.friendly_primaries_label();
    char f_str[32] = "";
    if (clip.f_number_x100 > 0U) {
        std::snprintf(f_str, sizeof(f_str), " | f/%.1f", static_cast<double>(clip.f_number_x100) / 100.0);
    }
    char img_desc[256];
    std::snprintf(
        img_desc, sizeof(img_desc),
        "Sony ILCE-7SM3 12-bit SRAW | %s%sISO %u (Base %u) | %u/%us%s | %uK (%s) | %s / %s",
        clip.lens_model[0] ? clip.lens_model : "",
        clip.lens_model[0] ? " | " : "",
        rated_ei, base_iso,
        clip.shutter_num ? clip.shutter_num : 1U,
        clip.shutter_den ? clip.shutter_den : 50U,
        f_str,
        static_cast<uint32_t>(std::lround(shot_k)),
        clip.wb_mode_label(),
        gamma_lbl.c_str(),
        prim_lbl.c_str());

    push_u32(blobs, 254U, 0U);                         // NewSubfileType
    push_u32(blobs, 256U, w);                          // ImageWidth
    push_u32(blobs, 257U, h);                          // ImageLength
    push_u16(blobs, 258U, 16U);                        // BitsPerSample
    push_u16(blobs, 259U, 1U);                         // Compression = Uncompressed
    push_u16(blobs, 262U, 32803U);                     // PhotometricInterpretation = CFA
    push_ascii(blobs, 270U, img_desc);                 // ImageDescription
    push_ascii(blobs, 271U, "SONY");                   // Make
    push_ascii(blobs, 272U, "ILCE-7SM3");              // Model
    push_u32(blobs, 273U, 0U);                         // StripOffsets placeholder
    push_u16(blobs, 274U, 1U);                         // Orientation
    push_u16(blobs, 277U, 1U);                         // SamplesPerPixel
    push_u32(blobs, 278U, h);                          // RowsPerStrip
    push_u32(blobs, 279U, strip_bytes);                // StripByteCounts
    push_u16(blobs, 284U, 1U);                         // PlanarConfiguration
    push_ascii(blobs, 305U, "a7s3-plus SRAW v3");      // Software
    if (!exif_dt.empty()) {
        push_ascii(blobs, 306U, exif_dt);              // DateTime
    }
    push_u16_2(blobs, 33421U, 2U, 2U);                 // CFARepeatPatternDim
    push_bytes(blobs, 33422U, 1U, {0, 1, 1, 2});       // CFAPattern = RGGB
    if (clip.shutter_num > 0U && clip.shutter_den > 0U) {
        push_urational(blobs, 33434U, {{clip.shutter_num, clip.shutter_den}}); // ExposureTime
    }
    if (clip.f_number_x100 > 0U) {
        push_urational(blobs, 33437U, {{clip.f_number_x100, 100U}});           // FNumber
    }
    push_u32(blobs, 34665U, 0U);                       // ExifIFD offset placeholder (0x8769)
    push_u16(blobs, 34855U, static_cast<uint16_t>(std::min<uint32_t>(65535U, rated_ei))); // PhotographicSensitivity
    push_bytes(blobs, 50706U, 1U, {1, 4, 0, 0});       // DNGVersion = 1.4.0.0
    push_bytes(blobs, 50707U, 1U, {1, 1, 0, 0});       // DNGBackwardVersion = 1.1.0.0
    push_ascii(blobs, 50708U, "Sony ILCE-7SM3");       // UniqueCameraModel
    push_u32(blobs, 50714U, clip.black_level);         // BlackLevel
    push_u32(blobs, 50717U, clip.white_level);         // WhiteLevel
    // Dual-Illuminant DNG 1.4 Calibration: StdA (2856K, 17) + D65 (6504K, 21)
    push_srational(blobs, 50721U, {
        { 5991, 10000}, {-1456, 10000}, { -455, 10000},
        {-4764, 10000}, {12135, 10000}, { 2980, 10000},
        { -707, 10000}, { 1425, 10000}, { 6701, 10000}
    }); // ColorMatrix1 (StdA 2856K)
    push_srational(blobs, 50722U, {
        { 6722, 10000}, {-1825, 10000}, { -778, 10000},
        {-1954, 10000}, {10485, 10000}, { 1682, 10000},
        { -124, 10000}, { 1658, 10000}, { 6985, 10000}
    }); // ColorMatrix2 (D65 6504K)
    push_urational(blobs, 50728U, {
        {static_cast<uint32_t>(std::max(1L, std::lround(as_shot_neutral[0] * 10000.0f))), 10000U},
        {static_cast<uint32_t>(std::max(1L, std::lround(as_shot_neutral[1] * 10000.0f))), 10000U},
        {static_cast<uint32_t>(std::max(1L, std::lround(as_shot_neutral[2] * 10000.0f))), 10000U}
    }); // AsShotNeutral
    push_srational(blobs, 50730U, {{static_cast<int32_t>(std::lround(total_baseline_ev * 1000.0f)), 1000}}); // BaselineExposure
    if (clip.camera_serial[0] != '\0') {
        push_ascii(blobs, 50735U, clip.camera_serial); // CameraSerialNumber
    }
    if (clip.focal_length_x100 > 0U) {
        uint32_t fn_spec = clip.f_number_x100 ? clip.f_number_x100 : 180U;
        push_urational(blobs, 50736U, {
            {clip.focal_length_x100, 100U}, {clip.focal_length_x100, 100U},
            {fn_spec, 100U}, {fn_spec, 100U}
        }); // DNG LensInfo
    }
    push_u16(blobs, 50778U, 17U);                      // CalibrationIlluminant1 = Standard Light A (2856K)
    push_u16(blobs, 50779U, 21U);                      // CalibrationIlluminant2 = D65 (6504K)
    push_bytes(blobs, 51043U, 1U, tc8);                // CinemaDNG TimeCodes
    push_srational(blobs, 51044U, {{static_cast<int32_t>(clip.fps_num), static_cast<int32_t>(clip.fps_den)}}); // CinemaDNG FrameRate
    if (clip.f_number_x100 > 0U) {
        push_urational(blobs, 51058U, {{clip.f_number_x100, 100U}}); // CinemaDNG TStop
    }
    if (clip.reel_name[0] != '\0') {
        push_ascii(blobs, 51081U, clip.reel_name);     // CinemaDNG ReelName
    }
    push_ascii(blobs, 51105U, "Sony ILCE-7SM3 (" + gamma_lbl + ")"); // CameraLabel

    std::sort(blobs.begin(), blobs.end(), [](const PendingBlob &a, const PendingBlob &b) {
        return a.tag < b.tag;
    });

    const uint32_t ifd0_off  = 8U;
    const uint32_t ifd0_end  = ifd0_off + 2U + static_cast<uint32_t>(blobs.size()) * 12U + 4U;
    const uint32_t exif_off  = (ifd0_end + 3U) & ~3U;
    const uint32_t exif_end  = exif_off + 2U + static_cast<uint32_t>(exif_blobs.size()) * 12U + 4U;
    const uint32_t extra_base = (exif_end + 3U) & ~3U;

    std::vector<uint8_t> extra;
    extra.reserve(1024);
    auto pack_ifd_entries = [&](const std::vector<PendingBlob> &src, std::vector<IfdEntry> &out_entries,
                                size_t *out_strip_idx, size_t *out_exif_idx) {
        out_entries.reserve(src.size());
        for (size_t i = 0; i < src.size(); ++i) {
            const auto &b = src[i];
            IfdEntry e{b.tag, b.type, b.count, 0U};
            if (out_strip_idx && b.tag == 273U) *out_strip_idx = i;
            if (out_exif_idx  && b.tag == 34665U) *out_exif_idx = i;
            if (b.bytes.size() <= 4U) {
                uint8_t inline4[4] = {0, 0, 0, 0};
                std::memcpy(inline4, b.bytes.data(), b.bytes.size());
                e.val_off = rd_u32(inline4);
            } else {
                while (extra.size() & 3U) extra.push_back(0U);
                e.val_off = extra_base + static_cast<uint32_t>(extra.size());
                extra.insert(extra.end(), b.bytes.begin(), b.bytes.end());
            }
            out_entries.push_back(e);
        }
    };

    std::vector<IfdEntry> ifd0_entries, exif_entries;
    size_t strip_off_entry_idx = 0, exif_off_entry_idx = 0;
    pack_ifd_entries(blobs, ifd0_entries, &strip_off_entry_idx, &exif_off_entry_idx);
    pack_ifd_entries(exif_blobs, exif_entries, nullptr, nullptr);

    const uint32_t pixel_data_off = (extra_base + static_cast<uint32_t>(extra.size()) + 15U) & ~15U;
    ifd0_entries[strip_off_entry_idx].val_off = pixel_data_off;
    ifd0_entries[exif_off_entry_idx].val_off  = exif_off;

    std::vector<uint8_t> header_buf(pixel_data_off, 0);
    header_buf[0] = 'I'; header_buf[1] = 'I';
    wr_u16(header_buf.data() + 2, 42U);
    wr_u32(header_buf.data() + 4, ifd0_off);

    auto emit_ifd = [&](uint32_t base, const std::vector<IfdEntry> &ents) {
        wr_u16(header_buf.data() + base, static_cast<uint16_t>(ents.size()));
        for (size_t i = 0; i < ents.size(); ++i) {
            uint8_t *ep = header_buf.data() + base + 2U + i * 12U;
            wr_u16(ep + 0, ents[i].tag);
            wr_u16(ep + 2, ents[i].type);
            wr_u32(ep + 4, ents[i].count);
            wr_u32(ep + 8, ents[i].val_off);
        }
        wr_u32(header_buf.data() + base + 2U + ents.size() * 12U, 0U);
    };
    emit_ifd(ifd0_off, ifd0_entries);
    emit_ifd(exif_off, exif_entries);
    if (!extra.empty()) {
        std::memcpy(header_buf.data() + extra_base, extra.data(), extra.size());
    }

    int fd = ::open(dng_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;

    auto write_all = [](int f, const void *buf, size_t n) -> bool {
        const uint8_t *p = static_cast<const uint8_t *>(buf);
        size_t done = 0;
        while (done < n) {
            ssize_t wr = ::write(f, p + done, n - done);
            if (wr <= 0) return false;
            done += static_cast<size_t>(wr);
        }
        return true;
    };

    bool ok = write_all(fd, header_buf.data(), header_buf.size());
    if (ok) {
        if (!wb_pre && src_stride == w) {
            ok = write_all(fd, bayer, strip_bytes);
        } else {
            const int32_t blk = static_cast<int32_t>(clip.black_level);
            const float phase_scale[4] = { dng_scale_r, dng_scale_g, dng_scale_g, dng_scale_b };
            std::vector<uint16_t> out_px(static_cast<size_t>(w) * h);
            for (uint32_t y = 0; y < h; ++y) {
                const uint16_t *sr = bayer + static_cast<size_t>(y) * src_stride;
                uint16_t *dr       = out_px.data() + static_cast<size_t>(y) * w;
                if (!wb_pre) {
                    std::memcpy(dr, sr, static_cast<size_t>(w) * sizeof(uint16_t));
                } else {
                    const uint32_t y_bit = (y & 1U) << 1;
                    for (uint32_t x = 0; x < w; ++x) {
                        float sc = phase_scale[y_bit | (x & 1U)];
                        int32_t dv = static_cast<int32_t>(sr[x]) - blk;
                        int32_t nv = blk + static_cast<int32_t>(std::lrintf(static_cast<float>(dv) * sc));
                        dr[x] = static_cast<uint16_t>(std::clamp(nv, 0, 65535));
                    }
                }
            }
            ok = write_all(fd, out_px.data(), strip_bytes);
        }
    }
    ::close(fd);
    return ok;
}

// ---------- Gyroflow v1.3 (.gcsv) Motion & Rolling-Shutter Telemetry Exporter ----------

static inline bool export_clip_gyroflow_gcsv(
    int sraw_fd,
    const ClipInfo &clip,
    const std::string &out_gcsv_path,
    size_t *out_sample_count = nullptr)
{
    if (sraw_fd < 0 || clip.frames.empty()) return false;

    std::vector<ImuSample> samples;
    samples.reserve(std::max<size_t>(clip.frames.size(), static_cast<size_t>(clip.total_gyro_samples)));

    for (size_t f = 0; f < clip.frames.size(); ++f) {
        const FrameEntry &fe = clip.frames[f];
        uint32_t n_imu = fe.gyro_bytes / sizeof(ImuSample);
        if (n_imu > 0U) {
            std::vector<ImuSample> f_imu(n_imu);
            uint64_t goff = fe.file_offset + clip.frame_hdr_size + fe.payload_len;
            if (pread_exact(sraw_fd, f_imu.data(), n_imu * sizeof(ImuSample), goff)) {
                samples.insert(samples.end(), f_imu.begin(), f_imu.end());
                continue;
            }
        }
        // Fallback for clips without trailing ImuSample payload: use exact FRM3 hardware VSYNC timestamp
        uint8_t fhdr[64] = {0};
        ImuSample fb{};
        if (pread_exact(sraw_fd, fhdr, std::min<uint32_t>(64U, clip.frame_hdr_size), fe.file_offset) &&
            rd_u32(fhdr + 0) == kFrameMagicFRM3) {
            fb.timestamp_ns = rd_u64(fhdr + 16);
        }
        if (fb.timestamp_ns == 0ULL) {
            double dt_s = (static_cast<double>(f) * clip.fps_den) / std::max(1U, clip.fps_num);
            fb.timestamp_ns = static_cast<uint64_t>(std::llround(dt_s * 1e9));
        }
        fb.ay = -9.80665f;
        samples.push_back(fb);
    }

    if (samples.empty()) return false;

    // Sort monotonically and anchor t=0 at the first sample's timestamp
    std::stable_sort(samples.begin(), samples.end(), [](const ImuSample &a, const ImuSample &b) {
        return a.timestamp_ns < b.timestamp_ns;
    });
    uint64_t t0_ns = samples.front().timestamp_ns;

    FILE *fp = std::fopen(out_gcsv_path.c_str(), "wb");
    if (!fp) return false;

    // Sony ILCE-7SM3 IMX510 12 MP full-frame 12-bit readout time: ~8.70 ms (3:2 Open Gate) / ~8.50 ms (16:9 4K)
    bool is_3x2 = (clip.active_h * 16U > clip.active_w * 10U);
    double readout_ms = is_3x2 ? 8.70 : 8.50;
    const char *vname = clip.reel_name[0] ? clip.reel_name : "C0001.SRAW";

    std::fprintf(fp,
                 "GYROFLOW IMU LOG\n"
                 "version,1.3\n"
                 "id,sony_ilce_7sm3_sraw_v3\n"
                 "orientation,XYZ\n"
                 "note,a7s3-plus 12-bit SRAW (%ux%u @ %.3f fps)\n"
                 "fwversion,5.01\n"
                 "timestamp,0\n"
                 "vendor,sony\n"
                 "videofilename,%s\n"
                 "lensprofile,Sony/Sony_a7SIII\n"
                 "frame_readout_time,%.2f\n"
                 "frame_readout_direction,0\n"
                 "tscale,0.000001\n"
                 "gscale,1.0\n"
                 "ascale,1.0\n"
                 "t,gx,gy,gz,ax,ay,az\n",
                 clip.active_w, clip.active_h,
                 static_cast<double>(clip.fps_num) / std::max(1U, clip.fps_den),
                 vname,
                 readout_ms);

    int64_t prev_us = -1;
    size_t written = 0;
    for (const auto &s : samples) {
        uint64_t rel_ns = (s.timestamp_ns >= t0_ns) ? (s.timestamp_ns - t0_ns) : 0ULL;
        int64_t t_us = static_cast<int64_t>((rel_ns + 500ULL) / 1000ULL);
        if (t_us <= prev_us) t_us = prev_us + 1;
        prev_us = t_us;
        std::fprintf(fp, "%lld,%.6f,%.6f,%.6f,%.5f,%.5f,%.5f\n",
                     static_cast<long long>(t_us),
                     s.gx, s.gy, s.gz,
                     s.ax, s.ay, s.az);
        ++written;
    }

    std::fclose(fp);
    if (out_sample_count) *out_sample_count = written;
    return (written > 0);
}

} // namespace sraw
