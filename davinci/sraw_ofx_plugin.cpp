/*
 * sraw_ofx_plugin.cpp — Native DaVinci Resolve OpenFX 1.4 Plugin (SRAWStudio.ofx.bundle)
 *
 * Provides "Sony 12-bit SRAW Reader" (Generator + Filter + General contexts) with:
 *   - Direct 12-bit .SRAW v3 (RDC4 SRAW-LT, RDC6 SRAW-HQ, RAW16) decoding + LRU frame cache
 *   - Direct Apple Metal GPU Compute on Resolve's MTLCommandQueue (_pMetalCmdQ, RGBA32Float VRAM)
 *   - Native DaVinci Wide Gamut / DaVinci Intermediate, Sony S-Log3 / S-Gamut3.Cine, ACEScct / AP1,
 *     Rec.709 Soft-Shoulder, and Linear S-Gamut3.Cine color science
 *   - Linear RAW Exposure (+-6 EV), As-Shot / Custom Kelvin & Tint WB, Channel-Correlated Highlight Recovery,
 *     and hardware-trilinear .cube 3D LUT loading & blending
 */

#include "ofxsImageEffect.h"
#include "ofxsMultiThread.h"
#include "ofxsProcessing.h"
#include "ofxsLog.h"

#include "sraw_ofx_metal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define kPluginName        "Sony 12-bit SRAW Reader"
#define kPluginGrouping    "a7s3-plus RAW"
#define kPluginDescription "Decode and grade Sony 12-bit .SRAW (SRAW LT / SRAW HQ) directly on Apple Metal GPU with automatic camera/lens RAW metadata detection in DaVinci Wide Gamut, S-Log3, ACEScct, or Rec.709."
#define kPluginIdentifier  "org.a7s3plus.resolve.SRAWReader"
#define kPluginVersionMaj  1
#define kPluginVersionMin  5

namespace {

// ---------- Process-Wide Thread-Safe .SRAW Clip & Decoded Bayer Frame Cache ----------

struct CachedClipHandle {
    std::string                                path;
    time_t                                     mtime   = 0;
    uint64_t                                   clip_id = 0;
    std::shared_ptr<sraw_ofx::OpenedSrawClip>  clip;
};

struct DecodedBayerFrame {
    uint64_t              cache_key      = 0;
    uint32_t              frame_idx      = 0;
    uint32_t              wb_kelvin      = 5500;
    uint32_t              iso            = 0;
    uint32_t              shutter_num    = 0;
    uint32_t              shutter_den    = 0;
    bool                  wb_premult     = false;
    std::vector<uint16_t> bayer;
};

static std::mutex g_sraw_cache_mtx;
static std::atomic<uint64_t> g_next_clip_id{1};
static std::unordered_map<std::string, CachedClipHandle> g_clip_cache;
static std::deque<std::shared_ptr<DecodedBayerFrame>> g_frame_lru;
static constexpr size_t kMaxCachedBayerFrames = 8;

static std::shared_ptr<sraw_ofx::OpenedSrawClip> get_or_open_clip(const std::string &path, uint64_t *out_clip_id = nullptr) {
    if (path.empty()) return nullptr;
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || st.st_size < 512) return nullptr;

    std::lock_guard<std::mutex> lk(g_sraw_cache_mtx);
    auto it = g_clip_cache.find(path);
    if (it != g_clip_cache.end() && it->second.mtime == st.st_mtime && it->second.clip && it->second.clip->info.valid) {
        if (out_clip_id) *out_clip_id = it->second.clip_id;
        return it->second.clip;
    }

    auto oc = std::make_shared<sraw_ofx::OpenedSrawClip>();
    if (!oc->open(path)) {
        return nullptr;
    }

    uint64_t cid = g_next_clip_id.fetch_add(1U);
    if (g_clip_cache.size() >= 16) {
        g_clip_cache.clear();
    }
    g_clip_cache[path] = CachedClipHandle{path, st.st_mtime, cid, oc};
    if (out_clip_id) *out_clip_id = cid;
    return oc;
}

static std::shared_ptr<const DecodedBayerFrame> get_or_decode_bayer_frame(
    const std::shared_ptr<sraw_ofx::OpenedSrawClip> &clip,
    uint64_t clip_id,
    uint32_t frame_idx)
{
    if (!clip || !clip->info.valid || clip->info.frames.empty()) return nullptr;
    if (frame_idx >= clip->info.frames.size()) {
        frame_idx = static_cast<uint32_t>(clip->info.frames.size() - 1U);
    }
    const uint64_t key = (clip_id << 24) | (static_cast<uint64_t>(frame_idx) + 1ULL);

    {
        std::lock_guard<std::mutex> lk(g_sraw_cache_mtx);
        for (auto it = g_frame_lru.begin(); it != g_frame_lru.end(); ++it) {
            if ((*it)->cache_key == key) {
                auto found = *it;
                g_frame_lru.erase(it);
                g_frame_lru.push_front(found);
                return found;
            }
        }
    }

    auto decoded = std::make_shared<DecodedBayerFrame>();
    decoded->cache_key = key;
    decoded->frame_idx = frame_idx;
    if (!clip->decode_frame_bayer(
            frame_idx,
            decoded->bayer,
            decoded->wb_kelvin,
            decoded->wb_premult,
            &decoded->iso,
            &decoded->shutter_num,
            &decoded->shutter_den)) {
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lk(g_sraw_cache_mtx);
        for (const auto &e : g_frame_lru) {
            if (e->cache_key == key) return e;
        }
        g_frame_lru.push_front(decoded);
        while (g_frame_lru.size() > kMaxCachedBayerFrames) {
            g_frame_lru.pop_back();
        }
    }
    return decoded;
}

static std::string format_clip_summary(const sraw::ClipInfo &ci) {
    const char *fmt_name = (ci.raw_fmt == 4U) ? "RDC4-LT 12-bit"
                         : (ci.raw_fmt == 5U) ? "RDC5-LTv2 12-bit"
                         : (ci.raw_fmt == 6U) ? "RDC6-HQ 12-bit"
                         : (ci.raw_fmt == 7U) ? "RDC7-LTv3 12-bit"
                         : "RAW16";
    const bool is_og = (ci.active_h * 16U > ci.active_w * 10U);
    double fps = (ci.fps_den > 0) ? (static_cast<double>(ci.fps_num) / static_cast<double>(ci.fps_den)) : 24.0;
    char tc[18] = {0};
    sraw::format_smpte_timecode(ci.tc_packed, ci.fps_num, ci.fps_den, tc);

    char buf[256];
    std::snprintf(
        buf, sizeof(buf),
        "%ux%u %s | %s | %.3f fps | %zu frames | TC %s",
        ci.active_w, ci.active_h,
        is_og ? "Open Gate 3:2" : "16:9",
        fmt_name, fps, ci.frames.size(), tc);
    return std::string(buf);
}

static std::string format_recorded_exposure(const sraw::ClipInfo &ci) {
    char sh_buf[64] = "N/A";
    if (ci.shutter_angle_mdeg >= 1000U && ci.shutter_num > 0U && ci.shutter_den > 0U) {
        std::snprintf(sh_buf, sizeof(sh_buf), "%.1f deg (%u/%us)",
                      ci.shutter_angle_mdeg / 1000.0, ci.shutter_num, ci.shutter_den);
    } else if (ci.shutter_num > 0U && ci.shutter_den > 0U) {
        std::snprintf(sh_buf, sizeof(sh_buf), "%u/%us", ci.shutter_num, ci.shutter_den);
    }

    char iso_buf[96];
    uint32_t s_iso = ci.iso ? ci.iso : 800U;
    uint32_t b_iso = ci.effective_base_iso();
    uint32_t e_iso = ci.effective_exposure_index();
    if (e_iso != s_iso) {
        std::snprintf(iso_buf, sizeof(iso_buf), "Base ISO %u -> %u EI (%+.2f EV)",
                      b_iso, e_iso, ci.cine_ei_ev_offset());
    } else if (b_iso != s_iso) {
        std::snprintf(iso_buf, sizeof(iso_buf), "ISO %u (Base %u)", s_iso, b_iso);
    } else {
        std::snprintf(iso_buf, sizeof(iso_buf), "ISO %u", s_iso);
    }

    char f_buf[32] = "";
    if (ci.f_number_x100 > 0U) {
        std::snprintf(f_buf, sizeof(f_buf), " | f/%.2g", ci.f_number_x100 / 100.0);
    }
    const char *lm_lbl = ci.log_mode_label();
    char lm_buf[32] = "";
    if (lm_lbl[0] != '\0') {
        std::snprintf(lm_buf, sizeof(lm_buf), " | %s", lm_lbl);
    }

    char out[256];
    std::snprintf(out, sizeof(out), "%s | Shutter %s%s%s", iso_buf, sh_buf, f_buf, lm_buf);
    return std::string(out);
}

static std::string format_recorded_color_wb(const sraw::ClipInfo &ci) {
    uint32_t wb = (ci.wb_kelvin >= 1500U && ci.wb_kelvin <= 20000U) ? ci.wb_kelvin : 5500U;
    std::string gamma_lbl = ci.friendly_gamma_label();
    std::string prim_lbl  = ci.friendly_primaries_label();
    char tint_buf[24] = "";
    if (ci.wb_tint_gm != 0) {
        std::snprintf(tint_buf, sizeof(tint_buf), ", Tint %+d", static_cast<int>(ci.wb_tint_gm));
    }
    char out[256];
    std::snprintf(
        out, sizeof(out),
        "%u K (%s%s) | Gamma: %s | Gamut: %s",
        wb, ci.wb_mode_label(), tint_buf, gamma_lbl.c_str(), prim_lbl.c_str());
    return std::string(out);
}

static std::string format_recorded_lens(const sraw::ClipInfo &ci) {
    if (ci.lens_model[0] == '\0' && ci.f_number_x100 == 0U && ci.focal_length_x100 == 0U && ci.ibis_mode > 2U) {
        return "Sony ILCE-7SM3 (E-Mount / Manual Lens)";
    }
    char out[256];
    int pos = 0;
    pos += std::snprintf(out + pos, sizeof(out) - static_cast<size_t>(pos), "%s",
                         ci.lens_model[0] ? ci.lens_model : "Sony E-Mount Lens");
    if (ci.focal_length_x100 > 0U) {
        if (ci.focal_length_35mm_x100 > 0U && ci.focal_length_35mm_x100 != ci.focal_length_x100) {
            pos += std::snprintf(out + pos, sizeof(out) - static_cast<size_t>(pos), " | %.1f mm (35mm eq %.1f mm)",
                                 ci.focal_length_x100 / 100.0, ci.focal_length_35mm_x100 / 100.0);
        } else {
            pos += std::snprintf(out + pos, sizeof(out) - static_cast<size_t>(pos), " | %.1f mm",
                                 ci.focal_length_x100 / 100.0);
        }
    }
    if (ci.f_number_x100 > 0U) {
        pos += std::snprintf(out + pos, sizeof(out) - static_cast<size_t>(pos), " | f/%.2g",
                             ci.f_number_x100 / 100.0);
    }
    if (ci.focus_distance_mm > 0U) {
        pos += std::snprintf(out + pos, sizeof(out) - static_cast<size_t>(pos), " | Focus %.2f m",
                             ci.focus_distance_mm / 1000.0);
    }
    const char *ibis = ci.ibis_mode_label();
    if (ibis[0] != '\0') {
        std::snprintf(out + pos, sizeof(out) - static_cast<size_t>(pos), " | %s", ibis);
    }
    return std::string(out);
}

// ---------- OpenFX ImageProcessor (Metal GPU + Multi-Core CPU Fallback) ----------

class SrawOfxProcessor : public OFX::ImageProcessor {
public:
    explicit SrawOfxProcessor(OFX::ImageEffect &effect)
        : OFX::ImageProcessor(effect) {}

    void configureCompressedMetal(
        std::shared_ptr<sraw_ofx::OpenedSrawClip> clip,
        uint32_t frame_idx,
        const sraw_ofx::OfxRenderParams &params,
        const std::string &lut_path)
    {
        m_FilterOnly     = false;
        m_CompressedGpu  = true;
        m_Clip           = std::move(clip);
        m_FrameIdx       = frame_idx;
        m_Params         = params;
        m_LutStorage     = lut_path;
        m_Params.lut_path = m_LutStorage.empty() ? nullptr : m_LutStorage.c_str();
    }

    void configureDebayer(
        std::shared_ptr<const DecodedBayerFrame> frame,
        const sraw_ofx::OfxRenderParams &params,
        const std::string &lut_path)
    {
        m_FilterOnly    = false;
        m_CompressedGpu = false;
        m_Frame         = std::move(frame);
        m_Params        = params;
        m_LutStorage    = lut_path;
        m_Params.lut_path = m_LutStorage.empty() ? nullptr : m_LutStorage.c_str();
    }

    void configureFilterOnly(
        OFX::Image *src_img,
        const sraw_ofx::OfxRenderParams &params,
        const std::string &lut_path)
    {
        m_FilterOnly = true;
        m_SrcImg     = src_img;
        m_Params     = params;
        m_LutStorage = lut_path;
        m_Params.lut_path = m_LutStorage.empty() ? nullptr : m_LutStorage.c_str();
    }

    void processImagesMetal() override {
#ifdef __APPLE__
        const OfxRectI &bounds = _dstImg->getBounds();
        m_Params.dst_w = static_cast<uint32_t>(std::max(0, bounds.x2 - bounds.x1));
        m_Params.dst_h = static_cast<uint32_t>(std::max(0, bounds.y2 - bounds.y1));

        if (m_FilterOnly) {
            if (m_SrcImg) {
                if (sraw_ofx::apply_filter_grade_metal(
                        _pMetalCmdQ, m_SrcImg->getPixelData(), _dstImg->getPixelData(), m_Params)) {
                    return;
                }
            }
            // If no source image in Generator mode with no file selected, fill clean black
            return;
        }

        if (m_CompressedGpu && m_Clip && !m_Clip->info.frames.empty()) {
            uint32_t fi = std::min<uint32_t>(m_FrameIdx, static_cast<uint32_t>(m_Clip->info.frames.size() - 1U));
            const sraw::FrameEntry &fe = m_Clip->info.frames[fi];
            if (sraw_ofx::render_compressed_to_ofx_metal(
                    _pMetalCmdQ,
                    m_Clip->fd,
                    fe.file_offset + m_Clip->info.frame_hdr_size,
                    fe.payload_len,
                    m_Clip->info.raw_fmt,
                    m_Clip->info.width,
                    m_Clip->info.height,
                    _dstImg->getPixelData(),
                    m_Params)) {
                return;
            }
        }

        if (m_Frame && !m_Frame->bayer.empty()) {
            sraw_ofx::render_bayer_to_ofx_metal(
                _pMetalCmdQ,
                m_Frame->bayer.data(),
                _dstImg->getPixelData(),
                m_Params);
        }
#endif
    }

    void multiThreadProcessImages(OfxRectI procWindow) override {
        const OfxRectI &bounds = _dstImg->getBounds();
        m_Params.dst_w         = static_cast<uint32_t>(std::max(0, bounds.x2 - bounds.x1));
        m_Params.dst_h         = static_cast<uint32_t>(std::max(0, bounds.y2 - bounds.y1));
        m_Params.dst_row_bytes = _dstImg->getRowBytes();
        if (m_Params.dst_row_bytes == 0) {
            m_Params.dst_row_bytes = static_cast<int32_t>(m_Params.dst_w * 4U * sizeof(float));
        }

        float *dst_ptr = static_cast<float *>(_dstImg->getPixelData());
        if (!dst_ptr) return;

        if (m_FilterOnly) {
            const float *src_ptr = m_SrcImg ? static_cast<const float *>(m_SrcImg->getPixelData()) : nullptr;
            int32_t src_rb       = m_SrcImg ? m_SrcImg->getRowBytes() : 0;
            if (src_rb == 0 && m_SrcImg) {
                src_rb = static_cast<int32_t>(m_Params.dst_w * 4U * sizeof(float));
            }
            sraw_ofx::apply_filter_grade_cpu_window(
                src_ptr, src_rb, dst_ptr, m_Params.dst_row_bytes,
                bounds.x1, bounds.y1,
                procWindow.x1, procWindow.y1, procWindow.x2, procWindow.y2,
                m_Params);
            return;
        }

        if (m_CompressedGpu && m_Clip) {
            auto fb = get_or_decode_bayer_frame(m_Clip, m_Params.cache_key >> 24, m_FrameIdx);
            if (fb && !fb->bayer.empty()) {
                sraw_ofx::render_bayer_to_ofx_cpu_window(
                    fb->bayer.data(),
                    dst_ptr,
                    bounds.x1, bounds.y1,
                    procWindow.x1, procWindow.y1, procWindow.x2, procWindow.y2,
                    m_Params);
            }
            return;
        }

        if (m_Frame && !m_Frame->bayer.empty()) {
            sraw_ofx::render_bayer_to_ofx_cpu_window(
                m_Frame->bayer.data(),
                dst_ptr,
                bounds.x1, bounds.y1,
                procWindow.x1, procWindow.y1, procWindow.x2, procWindow.y2,
                m_Params);
        }
    }

private:
    bool                                      m_FilterOnly    = false;
    bool                                      m_CompressedGpu = false;
    OFX::Image                               *m_SrcImg        = nullptr;
    std::shared_ptr<sraw_ofx::OpenedSrawClip> m_Clip;
    uint32_t                                  m_FrameIdx      = 0;
    std::shared_ptr<const DecodedBayerFrame>  m_Frame;
    sraw_ofx::OfxRenderParams                 m_Params;
    std::string                               m_LutStorage;
};

// ---------- OpenFX ImageEffect Instance ----------

class SrawReaderPlugin : public OFX::ImageEffect {
public:
    explicit SrawReaderPlugin(OfxImageEffectHandle handle, OFX::ContextEnum context)
        : OFX::ImageEffect(handle)
        , m_Context(context)
    {
        m_DstClip = fetchClip(kOfxImageEffectOutputClipName);
        if (m_Context != OFX::eContextGenerator) {
            m_SrcClip = fetchClip(kOfxImageEffectSimpleSourceClipName);
        }

        m_SrawPath          = fetchStringParam("srawFilePath");
        m_ClipInfo          = fetchStringParam("clipInfo");
        m_RecordedExposure  = paramExists("recordedExposure") ? fetchStringParam("recordedExposure") : nullptr;
        m_RecordedColor     = paramExists("recordedColor")    ? fetchStringParam("recordedColor")    : nullptr;
        m_RecordedLens      = paramExists("recordedLens")     ? fetchStringParam("recordedLens")     : nullptr;
        m_FramingMode       = fetchChoiceParam("framingMode");
        m_FrameOffset       = fetchIntParam("frameOffset");
        m_LoopClip          = fetchBooleanParam("loopClip");

        m_ColorScience      = fetchChoiceParam("colorScience");
        m_IsoPreset         = fetchChoiceParam("isoPreset");
        m_ExposureEV        = fetchDoubleParam("exposureEV");
        m_WbMode            = fetchChoiceParam("wbMode");
        m_WbKelvin          = fetchDoubleParam("wbKelvin");
        m_WbTint            = fetchDoubleParam("wbTint");
        m_LoadRecordedBtn   = paramExists("loadRecordedParams") ? fetchPushButtonParam("loadRecordedParams") : nullptr;
        m_HighlightRecovery = fetchDoubleParam("highlightRecovery");

        m_LutPath           = fetchStringParam("lutFilePath");
        m_LutIntensity      = fetchDoubleParam("lutIntensity");
        m_FlipVertical      = fetchBooleanParam("flipVertical");

        updateUiState(false);
    }

    bool getRegionOfDefinition(const OFX::RegionOfDefinitionArguments &args, OfxRectD &rod) override {
        (void)args;
        if (m_SrcClip && m_SrcClip->isConnected()) {
            return false; // Inherit timeline / input clip dimensions and apply Fit/Fill/1:1
        }
        std::string path;
        m_SrawPath->getValue(path);
        auto clip = get_or_open_clip(path);
        if (clip && clip->info.active_w > 0 && clip->info.active_h > 0) {
            rod.x1 = 0.0;
            rod.y1 = 0.0;
            rod.x2 = static_cast<double>(clip->info.active_w);
            rod.y2 = static_cast<double>(clip->info.active_h);
            return true;
        }
        rod.x1 = 0.0;
        rod.y1 = 0.0;
        rod.x2 = 4240.0;
        rod.y2 = 2832.0;
        return true;
    }

    bool getTimeDomain(OfxRangeD &range) override {
        std::string path;
        m_SrawPath->getValue(path);
        auto clip = get_or_open_clip(path);
        if (clip && !clip->info.frames.empty()) {
            range.min = 0.0;
            range.max = static_cast<double>(clip->info.frames.size());
            return true;
        }
        return false;
    }

    void changedParam(const OFX::InstanceChangedArgs &args, const std::string &paramName) override {
        (void)args;
        if (paramName == "srawFilePath") {
            updateUiState(true);
        } else if (paramName == "wbMode") {
            updateUiState(false);
        } else if (paramName == "loadRecordedParams") {
            copyRecordedParamsToCustomControls();
        }
    }

    void render(const OFX::RenderArguments &args) override {
        if (m_DstClip->getPixelDepth() != OFX::eBitDepthFloat ||
            m_DstClip->getPixelComponents() != OFX::ePixelComponentRGBA) {
            OFX::throwSuiteStatusException(kOfxStatErrUnsupported);
            return;
        }

        std::unique_ptr<OFX::Image> dst(m_DstClip->fetchImage(args.time));
        if (!dst) {
            OFX::throwSuiteStatusException(kOfxStatFailed);
            return;
        }

        std::string sraw_path;
        m_SrawPath->getValueAtTime(args.time, sraw_path);

        int cs_idx = 0, framing_idx = 0, wb_mode = 0, frame_offset = 0, iso_idx = 0;
        m_ColorScience->getValueAtTime(args.time, cs_idx);
        m_FramingMode->getValueAtTime(args.time, framing_idx);
        m_WbMode->getValueAtTime(args.time, wb_mode);
        m_FrameOffset->getValueAtTime(args.time, frame_offset);
        if (m_IsoPreset) m_IsoPreset->getValueAtTime(args.time, iso_idx);

        bool loop_clip = false, flip_vert = false;
        m_LoopClip->getValueAtTime(args.time, loop_clip);
        m_FlipVertical->getValueAtTime(args.time, flip_vert);

        double exp_ev = 0.0, wb_k = 5500.0, wb_tint = 0.0, hl_pct = 85.0, lut_pct = 100.0;
        m_ExposureEV->getValueAtTime(args.time, exp_ev);
        m_WbKelvin->getValueAtTime(args.time, wb_k);
        m_WbTint->getValueAtTime(args.time, wb_tint);
        m_HighlightRecovery->getValueAtTime(args.time, hl_pct);
        m_LutIntensity->getValueAtTime(args.time, lut_pct);

        std::string lut_path;
        m_LutPath->getValueAtTime(args.time, lut_path);

        uint64_t clip_id = 0;
        auto clip = get_or_open_clip(sraw_path, &clip_id);

        // Option 5 = Auto (Match Camera Recording Gamma: S-Log3 -> S-Log3/S-Gamut3.Cine, else Sony S-Cinetone / Rec.709)
        sraw_ofx::ResolveColorScience resolved_cs = sraw_ofx::CS_DAVINCI_WG_INTERMEDIATE;
        if (cs_idx == 5) {
            if (clip && clip->info.valid) {
                resolved_cs = clip->info.is_slog3_clip()
                    ? sraw_ofx::CS_SLOG3_SGAMUT3_CINE
                    : sraw_ofx::CS_REC709_SOFT;
            } else {
                resolved_cs = sraw_ofx::CS_DAVINCI_WG_INTERMEDIATE;
            }
        } else {
            resolved_cs = static_cast<sraw_ofx::ResolveColorScience>(std::clamp(cs_idx, 0, 4));
        }

        static constexpr uint32_t kIsoSteps[] = {
            0U, 80U, 100U, 160U, 200U, 320U, 400U, 640U, 800U, 1250U, 1600U, 2500U, 3200U, 6400U, 12800U, 25600U, 51200U, 102400U
        };
        sraw_ofx::OfxRenderParams rp{};
        rp.color_science  = resolved_cs;
        rp.framing        = static_cast<sraw_ofx::FramingMode>(std::clamp(framing_idx, 0, 2));
        rp.target_iso     = (iso_idx >= 0 && iso_idx < static_cast<int>(sizeof(kIsoSteps) / sizeof(kIsoSteps[0]))) ? kIsoSteps[iso_idx] : 0U;
        rp.exposure_ev    = static_cast<float>(exp_ev);
        rp.use_as_shot_wb = (wb_mode == 0);
        rp.wb_kelvin      = static_cast<float>(wb_k);
        rp.wb_tint        = static_cast<float>(wb_tint);
        rp.highlight_rec  = static_cast<float>(std::clamp(hl_pct / 100.0, 0.0, 1.0));
        rp.lut_intensity  = static_cast<float>(std::clamp(lut_pct / 100.0, 0.0, 1.0));
        rp.flip_vertical  = flip_vert;

        SrawOfxProcessor proc(*this);
        proc.setDstImg(dst.get());
        proc.setGPURenderArgs(args);
        proc.setRenderWindow(args.renderWindow);

        if (clip && !clip->info.frames.empty()) {
            int64_t total_f = static_cast<int64_t>(clip->info.frames.size());
            int64_t req_f   = static_cast<int64_t>(std::llround(args.time)) + static_cast<int64_t>(frame_offset);
            if (loop_clip && total_f > 0) {
                req_f %= total_f;
                if (req_f < 0) req_f += total_f;
            } else {
                req_f = std::clamp<int64_t>(req_f, 0, total_f - 1);
            }

            uint32_t fidx = static_cast<uint32_t>(req_f);
            rp.clip_exposure_index = clip->info.effective_exposure_index();
            rp.clip_wb_tint        = static_cast<float>(clip->info.wb_tint_gm);
#ifdef __APPLE__
            if (args.isEnabledMetalRender && args.pMetalCmdQ != nullptr) {
                uint32_t f_wb = clip->info.wb_kelvin, f_iso = clip->info.iso, f_shn = 0, f_shd = 0;
                bool wb_pre = ((clip->info.color_hint & 1U) != 0U);
                if (clip->read_frame_meta(fidx, f_wb, wb_pre, &f_iso, &f_shn, &f_shd)) {
                    rp.src_stride       = clip->info.width;
                    rp.act_w            = clip->info.active_w;
                    rp.act_h            = clip->info.active_h;
                    rp.black_level      = clip->info.black_level;
                    rp.white_level      = clip->info.white_level;
                    rp.clip_wb_kelvin   = f_wb;
                    rp.clip_iso         = f_iso ? f_iso : (clip->info.iso ? clip->info.iso : 800U);
                    rp.wb_premultiplied = wb_pre;
                    rp.cache_key        = (clip_id << 24) | (static_cast<uint64_t>(fidx) + 1ULL);

                    proc.configureCompressedMetal(clip, fidx, rp, lut_path);
                    proc.process();
                    return;
                }
            }
#endif
            auto decoded = get_or_decode_bayer_frame(clip, clip_id, fidx);
            if (decoded) {
                rp.src_stride       = clip->info.width;
                rp.act_w            = clip->info.active_w;
                rp.act_h            = clip->info.active_h;
                rp.black_level      = clip->info.black_level;
                rp.white_level      = clip->info.white_level;
                rp.clip_wb_kelvin   = decoded->wb_kelvin;
                rp.clip_iso         = decoded->iso ? decoded->iso : (clip->info.iso ? clip->info.iso : 800U);
                rp.wb_premultiplied = decoded->wb_premult;
                rp.cache_key        = decoded->cache_key;

                proc.configureDebayer(decoded, rp, lut_path);
                proc.process();
                return;
            }
        }

        // Filter fallback (when used on a Color Page node without an external .SRAW path)
        std::unique_ptr<OFX::Image> src;
        if (m_SrcClip && m_SrcClip->isConnected()) {
            src.reset(m_SrcClip->fetchImage(args.time));
        }
        proc.configureFilterOnly(src.get(), rp, lut_path);
        proc.process();
    }

private:
    void copyRecordedParamsToCustomControls() {
        std::string path;
        m_SrawPath->getValue(path);
        auto clip = get_or_open_clip(path);
        if (!clip || !clip->info.valid) return;

        const sraw::ClipInfo &ci = clip->info;
        m_WbMode->setValue(1); // Custom Kelvin & Tint
        m_WbKelvin->setEnabled(true);
        m_WbTint->setEnabled(true);
        if (ci.wb_kelvin >= 2000U && ci.wb_kelvin <= 12000U) {
            m_WbKelvin->setValue(static_cast<double>(ci.wb_kelvin));
        }
        m_WbTint->setValue(std::clamp(static_cast<double>(ci.wb_tint_gm), -100.0, 100.0));

        // Match nearest ISO preset to recorded Exposure Index (and fold any sub-step difference into Exposure EV)
        static constexpr uint32_t kIsoSteps[] = {
            0U, 80U, 100U, 160U, 200U, 320U, 400U, 640U, 800U, 1250U, 1600U, 2500U, 3200U, 6400U, 12800U, 25600U, 51200U, 102400U
        };
        uint32_t ei = ci.effective_exposure_index();
        int best_idx = 0;
        double best_ev_err = 999.0;
        for (int i = 1; i < static_cast<int>(sizeof(kIsoSteps) / sizeof(kIsoSteps[0])); ++i) {
            double err = std::fabs(std::log2(static_cast<double>(ei) / static_cast<double>(kIsoSteps[i])));
            if (err < best_ev_err) {
                best_ev_err = err;
                best_idx    = i;
            }
        }
        if (m_IsoPreset && best_idx > 0) {
            m_IsoPreset->setValue(best_idx);
            double res_ev = std::log2(static_cast<double>(ei) / static_cast<double>(kIsoSteps[best_idx]));
            m_ExposureEV->setValue((std::fabs(res_ev) < 0.02) ? 0.0 : std::clamp(res_ev, -6.0, 6.0));
        } else {
            m_ExposureEV->setValue(0.0);
        }
    }

    void updateUiState(bool syncClipWb) {
        int wb_mode = 0;
        m_WbMode->getValue(wb_mode);
        const bool custom_wb = (wb_mode != 0);
        m_WbKelvin->setEnabled(custom_wb);
        m_WbTint->setEnabled(custom_wb);

        std::string path;
        m_SrawPath->getValue(path);
        if (path.empty()) {
            m_ClipInfo->setValue("No .SRAW file selected (acts as Exposure / WB / 3D LUT node in Filter mode)");
            if (m_RecordedExposure) m_RecordedExposure->setValue("-");
            if (m_RecordedColor)    m_RecordedColor->setValue("-");
            if (m_RecordedLens)     m_RecordedLens->setValue("-");
            return;
        }
        auto clip = get_or_open_clip(path);
        if (!clip) {
            m_ClipInfo->setValue("Unable to open .SRAW file (verify path and permissions)");
            if (m_RecordedExposure) m_RecordedExposure->setValue("-");
            if (m_RecordedColor)    m_RecordedColor->setValue("-");
            if (m_RecordedLens)     m_RecordedLens->setValue("-");
            return;
        }
        m_ClipInfo->setValue(format_clip_summary(clip->info));
        if (m_RecordedExposure) m_RecordedExposure->setValue(format_recorded_exposure(clip->info));
        if (m_RecordedColor)    m_RecordedColor->setValue(format_recorded_color_wb(clip->info));
        if (m_RecordedLens)     m_RecordedLens->setValue(format_recorded_lens(clip->info));
        if (syncClipWb) {
            if (clip->info.wb_kelvin >= 2000U && clip->info.wb_kelvin <= 12000U) {
                m_WbKelvin->setValue(static_cast<double>(clip->info.wb_kelvin));
            }
            m_WbTint->setValue(std::clamp(static_cast<double>(clip->info.wb_tint_gm), -100.0, 100.0));
        }
    }

    OFX::ContextEnum       m_Context;
    OFX::Clip             *m_DstClip           = nullptr;
    OFX::Clip             *m_SrcClip           = nullptr;

    OFX::StringParam      *m_SrawPath          = nullptr;
    OFX::StringParam      *m_ClipInfo          = nullptr;
    OFX::StringParam      *m_RecordedExposure  = nullptr;
    OFX::StringParam      *m_RecordedColor     = nullptr;
    OFX::StringParam      *m_RecordedLens      = nullptr;
    OFX::ChoiceParam      *m_FramingMode       = nullptr;
    OFX::IntParam         *m_FrameOffset       = nullptr;
    OFX::BooleanParam     *m_LoopClip          = nullptr;

    OFX::ChoiceParam      *m_ColorScience      = nullptr;
    OFX::ChoiceParam      *m_IsoPreset         = nullptr;
    OFX::DoubleParam      *m_ExposureEV        = nullptr;
    OFX::ChoiceParam      *m_WbMode            = nullptr;
    OFX::DoubleParam      *m_WbKelvin          = nullptr;
    OFX::DoubleParam      *m_WbTint            = nullptr;
    OFX::PushButtonParam  *m_LoadRecordedBtn   = nullptr;
    OFX::DoubleParam      *m_HighlightRecovery = nullptr;

    OFX::StringParam   *m_LutPath           = nullptr;
    OFX::DoubleParam   *m_LutIntensity      = nullptr;
    OFX::BooleanParam  *m_FlipVertical      = nullptr;
};

// ---------- OpenFX Plugin Factory ----------

class SrawReaderFactory : public OFX::PluginFactoryHelper<SrawReaderFactory> {
public:
    SrawReaderFactory()
        : OFX::PluginFactoryHelper<SrawReaderFactory>(kPluginIdentifier, kPluginVersionMaj, kPluginVersionMin) {}

    void describe(OFX::ImageEffectDescriptor &desc) override {
        desc.setLabels(kPluginName, kPluginName, kPluginName);
        desc.setPluginGrouping(kPluginGrouping);
        desc.setPluginDescription(kPluginDescription);

        desc.addSupportedContext(OFX::eContextGenerator);
        desc.addSupportedContext(OFX::eContextFilter);
        desc.addSupportedContext(OFX::eContextGeneral);

        desc.addSupportedBitDepth(OFX::eBitDepthFloat);

        desc.setSingleInstance(false);
        desc.setHostFrameThreading(false);
        desc.setSupportsMultiResolution(true);
        desc.setSupportsTiles(false);
        desc.setTemporalClipAccess(false);
        desc.setRenderTwiceAlways(false);
        desc.setSupportsMultipleClipPARs(false);
        desc.setNoSpatialAwareness(false);

#ifdef __APPLE__
        desc.setSupportsMetalRender(true);
#endif
    }

    void describeInContext(OFX::ImageEffectDescriptor &desc, OFX::ContextEnum context) override {
        if (context != OFX::eContextGenerator) {
            OFX::ClipDescriptor *srcClip = desc.defineClip(kOfxImageEffectSimpleSourceClipName);
            srcClip->addSupportedComponent(OFX::ePixelComponentRGBA);
            srcClip->setTemporalClipAccess(false);
            srcClip->setSupportsTiles(false);
            srcClip->setIsMask(false);
            if (context == OFX::eContextGeneral) {
                srcClip->setOptional(true);
            }
        }

        OFX::ClipDescriptor *dstClip = desc.defineClip(kOfxImageEffectOutputClipName);
        dstClip->addSupportedComponent(OFX::ePixelComponentRGBA);
        dstClip->setSupportsTiles(false);

        OFX::PageParamDescriptor *page = desc.definePageParam("Controls");

        // 1. SRAW Source Group
        OFX::GroupParamDescriptor *grpSource = desc.defineGroupParam("grpSource");
        grpSource->setLabels("SRAW Source", "SRAW Source", "SRAW Source");
        grpSource->setOpen(true);
        page->addChild(*grpSource);

        {
            OFX::StringParamDescriptor *p = desc.defineStringParam("srawFilePath");
            p->setLabels("SRAW Clip (.SRAW)", "SRAW Clip", "SRAW Clip");
            p->setHint("Path to a Sony 12-bit .SRAW file (SRAW LT / SRAW HQ / RAW16)");
            p->setStringType(OFX::eStringTypeFilePath);
            p->setAnimates(false);
            p->setParent(*grpSource);
            page->addChild(*p);
        }
        {
            OFX::StringParamDescriptor *p = desc.defineStringParam("clipInfo");
            p->setLabels("Format & Timing", "Format & Timing", "Format & Timing");
            p->setHint("Active sensor resolution, SRAW codec, frame rate, frame count, and SMPTE start timecode");
            p->setStringType(OFX::eStringTypeLabel);
            p->setDefault("Select a .SRAW file to decode directly on Apple Metal GPU");
            p->setEvaluateOnChange(false);
            p->setAnimates(false);
            p->setParent(*grpSource);
            page->addChild(*p);
        }
        {
            OFX::StringParamDescriptor *p = desc.defineStringParam("recordedExposure");
            p->setLabels("Recorded Exposure", "Recorded Exposure", "Recorded Exposure");
            p->setHint("Recorded Sony sensor ISO / Base ISO / Cine EI, Shutter Speed / Angle, and Aperture");
            p->setStringType(OFX::eStringTypeLabel);
            p->setDefault("-");
            p->setEvaluateOnChange(false);
            p->setAnimates(false);
            p->setParent(*grpSource);
            page->addChild(*p);
        }
        {
            OFX::StringParamDescriptor *p = desc.defineStringParam("recordedColor");
            p->setLabels("Recorded Color & WB", "Recorded Color & WB", "Recorded Color & WB");
            p->setHint("Recorded camera White Balance Kelvin, WB mode, Tint, Capture Gamma, and Color Primaries");
            p->setStringType(OFX::eStringTypeLabel);
            p->setDefault("-");
            p->setEvaluateOnChange(false);
            p->setAnimates(false);
            p->setParent(*grpSource);
            page->addChild(*p);
        }
        {
            OFX::StringParamDescriptor *p = desc.defineStringParam("recordedLens");
            p->setLabels("Recorded Lens & IBIS", "Recorded Lens", "Recorded Lens");
            p->setHint("Recorded Sony E-Mount lens model, focal length, aperture, focus distance, and SteadyShot IBIS mode");
            p->setStringType(OFX::eStringTypeLabel);
            p->setDefault("-");
            p->setEvaluateOnChange(false);
            p->setAnimates(false);
            p->setParent(*grpSource);
            page->addChild(*p);
        }
        {
            OFX::ChoiceParamDescriptor *p = desc.defineChoiceParam("framingMode");
            p->setLabels("Framing", "Framing", "Framing");
            p->setHint("How the 3:2 Open Gate (4240x2832) or 16:9 RAW sensor frame maps onto the Resolve timeline");
            p->appendOption("Fit Aspect (Letterbox / Pillarbox)");
            p->appendOption("Fill Frame (Center Crop)");
            p->appendOption("1:1 Sensor Pixels (Centered)");
            p->setDefault(0);
            p->setAnimates(false);
            p->setParent(*grpSource);
            page->addChild(*p);
        }
        {
            OFX::IntParamDescriptor *p = desc.defineIntParam("frameOffset");
            p->setLabels("Frame Offset / Trim In", "Frame Offset", "Frame Offset");
            p->setHint("Frame offset added to the timeline frame index when indexing into the .SRAW clip");
            p->setRange(-1000000, 1000000);
            p->setDisplayRange(-500, 500);
            p->setDefault(0);
            p->setParent(*grpSource);
            page->addChild(*p);
        }
        {
            OFX::BooleanParamDescriptor *p = desc.defineBooleanParam("loopClip");
            p->setLabels("Loop Clip", "Loop Clip", "Loop Clip");
            p->setHint("Loop back to frame 0 instead of holding the final frame when the timeline exceeds clip length");
            p->setDefault(false);
            p->setAnimates(false);
            p->setParent(*grpSource);
            page->addChild(*p);
        }

        // 2. RAW Color & Exposure Group
        OFX::GroupParamDescriptor *grpColor = desc.defineGroupParam("grpColor");
        grpColor->setLabels("RAW Color & Exposure", "RAW Color & Exposure", "RAW Color & Exposure");
        grpColor->setOpen(true);
        page->addChild(*grpColor);

        {
            OFX::ChoiceParamDescriptor *p = desc.defineChoiceParam("colorScience");
            p->setLabels("Color Science", "Color Science", "Color Science");
            p->setHint("Target gamut and transfer function for DaVinci Resolve Color Management (RCM), ACES, or automatic camera-matched S-Log3 / S-Cinetone Rec.709");
            p->appendOption("DaVinci Wide Gamut / DaVinci Intermediate");
            p->appendOption("Sony S-Log3 / S-Gamut3.Cine");
            p->appendOption("ACEScct / AP1");
            p->appendOption("Sony S-Cinetone (Filmic Rec.709)");
            p->appendOption("Linear (Scene-Referred S-Gamut3.Cine)");
            p->appendOption("Auto (From SRAW Camera Metadata)");
            p->setDefault(5);
            p->setAnimates(false);
            p->setParent(*grpColor);
            page->addChild(*p);
        }
        {
            OFX::ChoiceParamDescriptor *p = desc.defineChoiceParam("isoPreset");
            p->setLabels("ISO", "ISO", "ISO");
            p->setHint("Re-expose 12-bit RAW to a target ISO relative to the camera's recorded ISO");
            const char *isoLabels[] = {
                "As Shot (Camera Metadata)",
                "ISO 80", "ISO 100", "ISO 160", "ISO 200", "ISO 320", "ISO 400",
                "ISO 640 (Base Normal)", "ISO 800 (Base S-Log3)",
                "ISO 1250", "ISO 1600", "ISO 2500", "ISO 3200", "ISO 6400",
                "ISO 12800 (High Base)", "ISO 25600", "ISO 51200", "ISO 102400"
            };
            for (const char *lbl : isoLabels) p->appendOption(lbl);
            p->setDefault(0);
            p->setParent(*grpColor);
            page->addChild(*p);
        }
        {
            OFX::DoubleParamDescriptor *p = desc.defineDoubleParam("exposureEV");
            p->setLabels("Exposure (EV)", "Exposure", "Exposure");
            p->setHint("Linear 12-bit RAW exposure adjustment in stops (EV) prior to OETF / tone mapping");
            p->setRange(-6.0, 6.0);
            p->setDisplayRange(-4.0, 4.0);
            p->setIncrement(0.05);
            p->setDefault(0.0);
            p->setParent(*grpColor);
            page->addChild(*p);
        }
        {
            OFX::ChoiceParamDescriptor *p = desc.defineChoiceParam("wbMode");
            p->setLabels("White Balance", "White Balance", "White Balance");
            p->setHint("Use camera As-Shot white balance metadata or dial in custom Kelvin & Tint");
            p->appendOption("As Shot (Camera Metadata)");
            p->appendOption("Custom Kelvin & Tint");
            p->setDefault(0);
            p->setAnimates(false);
            p->setParent(*grpColor);
            page->addChild(*p);
        }
        {
            OFX::DoubleParamDescriptor *p = desc.defineDoubleParam("wbKelvin");
            p->setLabels("Color Temp (K)", "Color Temp", "Color Temp");
            p->setHint("White balance color temperature in Kelvin (2000K - 12000K)");
            p->setRange(2000.0, 12000.0);
            p->setDisplayRange(2500.0, 10000.0);
            p->setIncrement(50.0);
            p->setDefault(5500.0);
            p->setParent(*grpColor);
            page->addChild(*p);
        }
        {
            OFX::DoubleParamDescriptor *p = desc.defineDoubleParam("wbTint");
            p->setLabels("Tint (G <-> M)", "Tint", "Tint");
            p->setHint("Green (-100) to Magenta (+100) white balance tint");
            p->setRange(-100.0, 100.0);
            p->setDisplayRange(-100.0, 100.0);
            p->setIncrement(1.0);
            p->setDefault(0.0);
            p->setParent(*grpColor);
            page->addChild(*p);
        }
        {
            OFX::PushButtonParamDescriptor *p = desc.definePushButtonParam("loadRecordedParams");
            p->setLabels("Load Recorded Params to Custom", "Load Recorded Params", "Load Recorded");
            p->setHint("Copy the clip's recorded camera ISO/EI, White Balance Kelvin, and Tint into Custom controls for fine grading");
            p->setParent(*grpColor);
            page->addChild(*p);
        }
        {
            OFX::DoubleParamDescriptor *p = desc.defineDoubleParam("highlightRecovery");
            p->setLabels("Highlight Recovery (%)", "Highlight Recovery", "Highlight Recovery");
            p->setHint("Channel-correlated linear highlight reconstruction for clipped Bayer channels");
            p->setRange(0.0, 100.0);
            p->setDisplayRange(0.0, 100.0);
            p->setIncrement(1.0);
            p->setDefault(85.0);
            p->setParent(*grpColor);
            page->addChild(*p);
        }

        // 3. 3D LUT Group
        OFX::GroupParamDescriptor *grpLut = desc.defineGroupParam("grpLut");
        grpLut->setLabels("3D LUT (.cube)", "3D LUT (.cube)", "3D LUT (.cube)");
        grpLut->setOpen(true);
        page->addChild(*grpLut);

        {
            OFX::StringParamDescriptor *p = desc.defineStringParam("lutFilePath");
            p->setLabels("3D LUT File (.cube)", "3D LUT File", "3D LUT File");
            p->setHint("Optional .cube 3D LUT sampled with hardware trilinear interpolation on Apple Metal GPU");
            p->setStringType(OFX::eStringTypeFilePath);
            p->setAnimates(false);
            p->setParent(*grpLut);
            page->addChild(*p);
        }
        {
            OFX::DoubleParamDescriptor *p = desc.defineDoubleParam("lutIntensity");
            p->setLabels("3D LUT Intensity (%)", "LUT Intensity", "LUT Intensity");
            p->setHint("Blend factor between raw color science output (0%) and .cube 3D LUT output (100%)");
            p->setRange(0.0, 100.0);
            p->setDisplayRange(0.0, 100.0);
            p->setIncrement(1.0);
            p->setDefault(100.0);
            p->setParent(*grpLut);
            page->addChild(*p);
        }
        {
            OFX::BooleanParamDescriptor *p = desc.defineBooleanParam("flipVertical");
            p->setLabels("Flip Vertical", "Flip Vertical", "Flip Vertical");
            p->setHint("Invert vertical scanline orientation for non-canonical OpenFX hosts");
            p->setDefault(false);
            p->setAnimates(false);
            p->setParent(*grpLut);
            page->addChild(*p);
        }
    }

    OFX::ImageEffect *createInstance(OfxImageEffectHandle handle, OFX::ContextEnum context) override {
        return new SrawReaderPlugin(handle, context);
    }
};

} // namespace

void OFX::Plugin::getPluginIDs(OFX::PluginFactoryArray &factoryArray) {
    static SrawReaderFactory srawReader;
    factoryArray.push_back(&srawReader);
}
