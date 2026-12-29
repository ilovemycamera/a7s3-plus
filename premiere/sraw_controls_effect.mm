/*
 * sraw_controls_effect.mm — Native Adobe Premiere Pro & After Effects Effect Controls Plugins:
 *
 *   1) Compiled with -DSRAW_SOURCE_SETTINGS_MODE=1 -> SRAWSourceSettings.plugin
 *      Match Name: "A7S3.SRAWSourceSettings"
 *      Automatically bound to the "Source (<clip>.SRAW)" tab in Premiere Pro's dockable
 *      Effect Controls panel via PF_SourceSettingsSuite + PF_Cmd_TRANSLATE_PARAMS_TO_PREFS,
 *      driving 12-bit Bayer RAW ISO, Exposure, White Balance (Kelvin, Tint & Eyedropper),
 *      Sony S-Cinetone / S-Log3 / Rec.709 color science, Highlight Recovery, and .cube 3D LUT
 *      directly on Apple Metal GPU before demosaicing.
 *
 *   2) Compiled without SRAW_SOURCE_SETTINGS_MODE -> SRAWControls.plugin
 *      Match Name: "A7S3.SRAWControls" ("Effects -> Video Effects -> Sony SRAW -> Sony SRAW Controls")
 *      Real-time 32-bit float (BGRA_4444_32f / 16bpc / 8bpc) timeline grading effect with
 *      Shot ISO -> Target ISO re-exposure, Exposure EV, 1-click Neutral Eyedropper WB,
 *      Kelvin & Tint, S-Log3 <-> Sony S-Cinetone / Rec.709 transforms, Highlight Roll-Off,
 *      Contrast, Saturation, and .cube 3D LUT support.
 */

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include "AEConfig.h"
#include "SPBasic.h"
#include "AE_Effect.h"
#include "AE_EffectCB.h"
#include "AE_EffectCBSuites.h"
#include "AE_EffectSuites.h"
#include "AE_Macros.h"
#include "Param_Utils.h"
#include "PrSDKAESupport.h"
#include "PrSDKPixelFormat.h"

#include "sraw_codec.h"
#include "sraw_metal_ui.h"
#include "sraw_source_cmd.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

#define SRAW_FX_MAJOR_VERSION 1
#define SRAW_FX_MINOR_VERSION 5
#define SRAW_FX_BUG_VERSION   1
#define SRAW_FX_STAGE_VERSION PF_Stage_RELEASE
#define SRAW_FX_BUILD_VERSION 0

// Must match PiPL AE_Effect_Global_OutFlags & AE_Effect_Global_OutFlags_2 bit-for-bit
static constexpr PF_OutFlags kSrawGlobalOutFlags =
    PF_OutFlag_USE_OUTPUT_EXTENT |
    PF_OutFlag_PIX_INDEPENDENT |
    PF_OutFlag_DEEP_COLOR_AWARE |
    PF_OutFlag_SEND_UPDATE_PARAMS_UI; // 0x06000440

static constexpr PF_OutFlags2 kSrawGlobalOutFlags2 =
    PF_OutFlag2_PRESERVES_FULLY_OPAQUE_PIXELS; // 0x00000100

namespace {

static constexpr uint32_t kIsoTable[] = {
    0U,      // 1: As Shot (Baked Base / Camera ISO)
    80U,     // 2
    100U,    // 3
    160U,    // 4
    200U,    // 5
    320U,    // 6
    400U,    // 7
    640U,    // 8  (Base Normal)
    800U,    // 9  (Base S-Log3)
    1250U,   // 10
    1600U,   // 11
    2500U,   // 12
    3200U,   // 13
    6400U,   // 14
    12800U,  // 15 (Dual-Base High)
    16000U,  // 16 (S-Log3 High Base)
    25600U,  // 17
    51200U,  // 18
    102400U  // 19
};
static constexpr int kNumIsoChoices = static_cast<int>(sizeof(kIsoTable) / sizeof(kIsoTable[0]));

static constexpr const char *kIsoMenuStr =
    "As Shot (Baked Base / Camera ISO)|"
    "ISO 80|"
    "ISO 100|"
    "ISO 160|"
    "ISO 200|"
    "ISO 320|"
    "ISO 400|"
    "ISO 640 (Base Normal)|"
    "ISO 800 (Base S-Log3)|"
    "ISO 1250|"
    "ISO 1600|"
    "ISO 2500|"
    "ISO 3200|"
    "ISO 6400|"
    "ISO 12800 (Dual-Base High)|"
    "ISO 16000 (S-Log3 High Base)|"
    "ISO 25600|"
    "ISO 51200|"
    "ISO 102400";

#ifndef SRAW_SOURCE_SETTINGS_MODE
static constexpr uint32_t kBaseIsoTable[] = {
    0U,     // 1: Auto (Baked From SRAW: 640 / 800)
    640U,   // 2: ISO 640 (Base Normal / PP Off)
    800U,   // 3: ISO 800 (Base S-Log3 / Cine EI)
    1600U,  // 4
    3200U,  // 5
    12800U, // 6: ISO 12800 (Dual-Base High)
    16000U  // 7: ISO 16000 (S-Log3 Flexible High Base)
};
static constexpr int kNumBaseIsoChoices = static_cast<int>(sizeof(kBaseIsoTable) / sizeof(kBaseIsoTable[0]));

static constexpr const char *kBaseIsoMenuStr =
    "Auto (Baked From SRAW: 640 / 800)|"
    "ISO 640 (Base Normal)|"
    "ISO 800 (Base S-Log3)|"
    "ISO 1600|"
    "ISO 3200|"
    "ISO 12800 (Dual-Base High)|"
    "ISO 16000 (S-Log3 Dual-Base High)";
#endif

#ifdef SRAW_SOURCE_SETTINGS_MODE
enum {
    PARAM_INPUT = 0,
    PARAM_COLOR_PROFILE,
    PARAM_TARGET_ISO,
    PARAM_EXPOSURE_EV,
    PARAM_WB_MODE,
    PARAM_WB_PICKER,
    PARAM_WB_KELVIN,
    PARAM_WB_TINT,
    PARAM_HIGHLIGHT_REC,
    PARAM_CONTRAST,
    PARAM_SATURATION,
    PARAM_LUT_ENABLE,
    PARAM_LUT_BROWSE,
    PARAM_LUT_INTENSITY,
    PARAM_METAL_GPU,
    PARAM_OPEN_SCOPES,
    PARAM_COUNT
};
#else
enum {
    PARAM_INPUT = 0,
    PARAM_PROFILE_TRANSFORM,
    PARAM_SHOT_BASE_ISO,
    PARAM_TARGET_ISO,
    PARAM_EXPOSURE_EV,
    PARAM_WB_MODE,
    PARAM_WB_PICKER,
    PARAM_WB_KELVIN,
    PARAM_WB_TINT,
    PARAM_HIGHLIGHT_ROLLOFF,
    PARAM_CONTRAST,
    PARAM_SATURATION,
    PARAM_LUT_ENABLE,
    PARAM_LUT_BROWSE,
    PARAM_LUT_INTENSITY,
    PARAM_COUNT
};
#endif

// Flat POD sequence_data (contains zero pointers so Premiere/AE serializes it directly into .prproj/.aep!)
struct SrawEffectSeqData {
    uint32_t magic          = 0x53525351U; // 'SRSQ'
    uint32_t version        = 1U;
    uint32_t clip_wb_kelvin = 5500U;
    uint32_t clip_iso       = 800U;
    uint32_t is_slog3       = 0U;
    uint32_t raw_fmt        = 7U;
    uint32_t initialized    = 0U;
    uint32_t clip_base_iso  = 0U;          // Native Sony Dual Base ISO (640 / 800 / 12800 / 16000)
    char     clip_path[1024] = {0};
    char     lut_path[256]   = {0};
};

static SrawEffectSeqData *lock_seq_data(PF_InData *in_data, PF_Handle h) {
    if (!in_data || !h || !in_data->utils || !in_data->utils->host_lock_handle) {
        return h ? reinterpret_cast<SrawEffectSeqData *>(*h) : nullptr;
    }
    auto *p = reinterpret_cast<SrawEffectSeqData *>(PF_LOCK_HANDLE(h));
    if (p && p->magic != 0x53525351U) {
        *p = SrawEffectSeqData{};
    }
    return p;
}

static void unlock_seq_data(PF_InData *in_data, PF_Handle h) {
    if (in_data && h && in_data->utils && in_data->utils->host_unlock_handle) {
        PF_UNLOCK_HANDLE(h);
    }
}

static float srgb_u8_to_linear(uint8_t c) {
    float u = static_cast<float>(c) * (1.0f / 255.0f);
    return (u <= 0.04045f) ? (u * (1.0f / 12.92f)) : std::pow((u + 0.055f) * (1.0f / 1.055f), 2.4f);
}

// Convert a sampled Eyedropper pixel (R, G, B) into updated (Kelvin, Tint) relative to current (cur_k, cur_tint)
static void neutralize_wb_from_rgb_sample(
    uint8_t r8,
    uint8_t g8,
    uint8_t b8,
    float cur_k,
    float cur_tint,
    float &out_k,
    float &out_tint)
{
    float rl = std::max(1e-4f, srgb_u8_to_linear(r8));
    float gl = std::max(1e-4f, srgb_u8_to_linear(g8));
    float bl = std::max(1e-4f, srgb_u8_to_linear(b8));

    // compute_wb_gains(K): r_gain ~ K^(+0.52), b_gain ~ K^(-0.62) -> r/b ~ K^(1.14)
    // To equalize R * (K_new/K_cur)^0.52 == B * (K_new/K_cur)^(-0.62) -> K_new = K_cur * (B / R)^(1 / 1.14)
    float k_base = std::clamp(cur_k, 2000.0f, 12000.0f);
    float k_ratio = std::pow(std::clamp(bl / rl, 0.15f, 6.5f), 1.0f / 1.14f);
    out_k = std::clamp(std::round((k_base * k_ratio) / 25.0f) * 25.0f, 2000.0f, 12000.0f);

    float rk = std::pow(out_k / k_base, 0.52f);
    float r_after = std::max(1e-4f, rl * rk);
    // rg and bg are multiplied by exp2(+tint / 300) -> tint_delta = 300 * log2(G / R_after)
    float tint_delta = 300.0f * std::log2(std::clamp(gl / r_after, 0.4f, 2.5f));
    out_tint = std::clamp(std::round(cur_tint + tint_delta), -100.0f, 100.0f);
}

static bool prompt_for_cube_lut(std::string &out_path) {
    __block bool chosen = false;
    __block std::string picked;
    auto run_panel = ^{
        @autoreleasepool {
            NSOpenPanel *panel = [NSOpenPanel openPanel];
            [panel setTitle:@"Select 3D LUT (.cube)"];
            [panel setCanChooseFiles:YES];
            [panel setCanChooseDirectories:NO];
            [panel setAllowsMultipleSelection:NO];
            [panel setAllowedFileTypes:@[@"cube", @"CUBE"]];
            if ([panel runModal] == NSModalResponseOK && [[panel URLs] count] > 0) {
                const char *u8 = [[[panel URLs] firstObject].path UTF8String];
                if (u8 && u8[0]) {
                    sraw::CubeLut3D testLut;
                    if (sraw::load_cube_lut_3d(u8, testLut)) {
                        picked = u8;
                        chosen = true;
                    } else {
                        NSAlert *al = [[NSAlert alloc] init];
                        [al setAlertStyle:NSAlertStyleWarning];
                        [al setMessageText:@"Invalid 3D LUT (.cube)"];
                        [al setInformativeText:@"Please select a valid 3D .cube LUT containing LUT_3D_SIZE."];
                        [al runModal];
                    }
                }
            }
        }
    };
    if ([NSThread isMainThread]) {
        run_panel();
    } else {
        dispatch_sync(dispatch_get_main_queue(), run_panel);
    }
    if (chosen) out_path = picked;
    return chosen;
}

static PF_Err GlobalSetup(
    PF_InData *in_data,
    PF_OutData *out_data,
    PF_ParamDef * /*params*/[],
    PF_LayerDef * /*output*/)
{
    out_data->my_version = PF_VERSION(
        SRAW_FX_MAJOR_VERSION,
        SRAW_FX_MINOR_VERSION,
        SRAW_FX_BUG_VERSION,
        SRAW_FX_STAGE_VERSION,
        SRAW_FX_BUILD_VERSION);

    out_data->out_flags  = kSrawGlobalOutFlags;
    out_data->out_flags2 = kSrawGlobalOutFlags2;

    if (in_data && in_data->appl_id == 'PrMr' && in_data->pica_basicP) {
#ifdef SRAW_SOURCE_SETTINGS_MODE
        const void *ssRaw = nullptr;
        if (in_data->pica_basicP->AcquireSuite(kPFSourceSettingsSuite, kPFSourceSettingsSuiteVersion2, &ssRaw) == kSPNoError ||
            in_data->pica_basicP->AcquireSuite(kPFSourceSettingsSuite, kPFSourceSettingsSuiteVersion1, &ssRaw) == kSPNoError) {
            auto *ss = reinterpret_cast<const PF_SourceSettingsSuite *>(ssRaw);
            if (ss && ss->SetIsSourceSettingsEffect) {
                ss->SetIsSourceSettingsEffect(in_data->effect_ref, true);
            }
            in_data->pica_basicP->ReleaseSuite(kPFSourceSettingsSuite, kPFSourceSettingsSuiteVersion2);
        }
#else
        const void *pfRaw = nullptr;
        if (in_data->pica_basicP->AcquireSuite(kPFPixelFormatSuite, kPFPixelFormatSuiteVersion1, &pfRaw) == kSPNoError) {
            auto *pfs = reinterpret_cast<const PF_PixelFormatSuite1 *>(pfRaw);
            if (pfs) {
                pfs->ClearSupportedPixelFormats(in_data->effect_ref);
                pfs->AddSupportedPixelFormat(in_data->effect_ref, PrPixelFormat_BGRA_4444_32f);
                pfs->AddSupportedPixelFormat(in_data->effect_ref, PrPixelFormat_BGRA_4444_8u);
            }
            in_data->pica_basicP->ReleaseSuite(kPFPixelFormatSuite, kPFPixelFormatSuiteVersion1);
        }
#endif
    }
    return PF_Err_NONE;
}

static PF_Err ParamsSetup(
    PF_InData *in_data,
    PF_OutData *out_data,
    PF_ParamDef * /*params*/[],
    PF_LayerDef * /*output*/)
{
    PF_ParamDef def;

#ifdef SRAW_SOURCE_SETTINGS_MODE
    PF_ADD_POPUPX(
        "Color Profile",
        5,
        1,
        "Auto (S-Cinetone / S-Log3)|"
        "Sony S-Cinetone (Filmic Rec.709)|"
        "Sony S-Log3 / S-Gamut3.Cine|"
        "Linear Rec.709 (32-bit Float)|"
        "Rec.709 Standard",
        PF_ParamFlag_NONE,
        PARAM_COLOR_PROFILE);

    PF_ADD_POPUPX(
        "ISO",
        kNumIsoChoices,
        1,
        kIsoMenuStr,
        PF_ParamFlag_NONE,
        PARAM_TARGET_ISO);
#else
    PF_ADD_POPUPX(
        "Color Transform",
        5,
        1,
        "Keep Input Profile|"
        "S-Log3 -> Sony S-Cinetone|"
        "S-Log3 -> Rec.709 Standard|"
        "Rec.709 -> Sony S-Cinetone Roll-Off|"
        "Rec.709 -> Sony S-Log3",
        PF_ParamFlag_NONE,
        PARAM_PROFILE_TRANSFORM);

    PF_ADD_POPUPX(
        "Shot Base ISO",
        kNumBaseIsoChoices,
        1,
        kBaseIsoMenuStr,
        PF_ParamFlag_NONE,
        PARAM_SHOT_BASE_ISO);

    PF_ADD_POPUPX(
        "Target ISO",
        kNumIsoChoices,
        1,
        kIsoMenuStr,
        PF_ParamFlag_NONE,
        PARAM_TARGET_ISO);
#endif

    PF_ADD_FLOAT_SLIDERX(
        "Exposure Offset (EV)",
        -6.0, 6.0, -4.0, 4.0, 0.0,
        2, PF_ValueDisplayFlag_NONE, PF_ParamFlag_NONE,
        PARAM_EXPOSURE_EV);

    PF_ADD_POPUPX(
        "White Balance",
        2,
        1,
        "As Shot (Camera WB)|Custom Kelvin & Tint",
        PF_ParamFlag_SUPERVISE,
        PARAM_WB_MODE);

    AEFX_CLR_STRUCT(def);
    def.flags = PF_ParamFlag_SUPERVISE | PF_ParamFlag_CANNOT_TIME_VARY;
    PF_ADD_COLOR("Neutral Eyedropper", 128, 128, 128, PARAM_WB_PICKER);

    PF_ADD_FLOAT_SLIDERX(
        "Color Temp (K)",
        2000.0, 12000.0, 2500.0, 10000.0, 5500.0,
        0, PF_ValueDisplayFlag_NONE, PF_ParamFlag_NONE,
        PARAM_WB_KELVIN);

    PF_ADD_FLOAT_SLIDERX(
        "Tint (Green / Mag)",
        -100.0, 100.0, -100.0, 100.0, 0.0,
        0, PF_ValueDisplayFlag_NONE, PF_ParamFlag_NONE,
        PARAM_WB_TINT);

#ifdef SRAW_SOURCE_SETTINGS_MODE
    PF_ADD_FLOAT_SLIDERX(
        "Highlight Recovery",
        0.0, 100.0, 0.0, 100.0, 100.0,
        0, PF_ValueDisplayFlag_PERCENT, PF_ParamFlag_NONE,
        PARAM_HIGHLIGHT_REC);
#else
    PF_ADD_FLOAT_SLIDERX(
        "Highlight Roll-Off",
        0.0, 100.0, 0.0, 100.0, 35.0,
        0, PF_ValueDisplayFlag_PERCENT, PF_ParamFlag_NONE,
        PARAM_HIGHLIGHT_ROLLOFF);
#endif

    PF_ADD_FLOAT_SLIDERX(
        "Contrast",
        -100.0, 100.0, -100.0, 100.0, 0.0,
        0, PF_ValueDisplayFlag_NONE, PF_ParamFlag_NONE,
        PARAM_CONTRAST);

    PF_ADD_FLOAT_SLIDERX(
        "Saturation",
        -100.0, 100.0, -100.0, 100.0, 0.0,
        0, PF_ValueDisplayFlag_NONE, PF_ParamFlag_NONE,
        PARAM_SATURATION);

    PF_ADD_CHECKBOXX(
        "Apply 3D LUT (.cube)",
        FALSE,
        PF_ParamFlag_SUPERVISE,
        PARAM_LUT_ENABLE);

    PF_ADD_BUTTON(
        "3D LUT File",
        "Load .cube...",
        PF_PUI_NONE,
        PF_ParamFlag_SUPERVISE | PF_ParamFlag_CANNOT_TIME_VARY,
        PARAM_LUT_BROWSE);

    PF_ADD_FLOAT_SLIDERX(
        "3D LUT Intensity",
        0.0, 100.0, 0.0, 100.0, 100.0,
        0, PF_ValueDisplayFlag_PERCENT, PF_ParamFlag_NONE,
        PARAM_LUT_INTENSITY);

#ifdef SRAW_SOURCE_SETTINGS_MODE
    PF_ADD_CHECKBOXX(
        "Apple Metal GPU Debayer",
        TRUE,
        PF_ParamFlag_CANNOT_TIME_VARY,
        PARAM_METAL_GPU);

    PF_ADD_BUTTON(
        "RAW Scopes",
        "RGB Waveform...",
        PF_PUI_NONE,
        PF_ParamFlag_SUPERVISE | PF_ParamFlag_CANNOT_TIME_VARY,
        PARAM_OPEN_SCOPES);
#endif

    out_data->num_params = PARAM_COUNT;
    return PF_Err_NONE;
}

#ifdef SRAW_SOURCE_SETTINGS_MODE
static bool query_source_clip_metadata(PF_InData *in_data, SrawEffectSeqData *seq) {
    if (!in_data || !seq || in_data->appl_id != 'PrMr' || !in_data->pica_basicP) return false;
    const void *ssRaw = nullptr;
    if (in_data->pica_basicP->AcquireSuite(kPFSourceSettingsSuite, kPFSourceSettingsSuiteVersion2, &ssRaw) != kSPNoError &&
        in_data->pica_basicP->AcquireSuite(kPFSourceSettingsSuite, kPFSourceSettingsSuiteVersion1, &ssRaw) != kSPNoError) {
        return false;
    }
    bool got = false;
    auto *ss = reinterpret_cast<const PF_SourceSettingsSuite *>(ssRaw);
    if (ss && ss->PerformSourceSettingsCommand) {
        sraw::SourceSettingsCommandPacket pkt{};
        if (ss->PerformSourceSettingsCommand(in_data->effect_ref, &pkt, sizeof(pkt)) == PF_Err_NONE &&
            pkt.magic == sraw::kSourceCmdMagic) {
            seq->clip_wb_kelvin = (pkt.clip_wb_kelvin >= 2000U && pkt.clip_wb_kelvin <= 12000U) ? pkt.clip_wb_kelvin : 5500U;
            seq->is_slog3       = pkt.is_slog3;
            seq->clip_base_iso  = pkt.clip_base_iso ? pkt.clip_base_iso : (pkt.is_slog3 ? 800U : 640U);
            seq->clip_iso       = pkt.clip_exposure_index ? pkt.clip_exposure_index : (pkt.clip_iso ? pkt.clip_iso : seq->clip_base_iso);
            seq->raw_fmt        = pkt.raw_fmt;
            seq->initialized    = 1U;
            std::strncpy(seq->clip_path, pkt.clip_path, sizeof(seq->clip_path) - 1U);
            got = true;
        }
    }
    in_data->pica_basicP->ReleaseSuite(kPFSourceSettingsSuite, kPFSourceSettingsSuiteVersion2);
    return got;
}
#endif

static PF_Err SequenceSetup(
    PF_InData *in_data,
    PF_OutData *out_data,
    PF_ParamDef *params[])
{
    PF_Handle seqH = PF_NEW_HANDLE(sizeof(SrawEffectSeqData));
    if (!seqH) return PF_Err_OUT_OF_MEMORY;
    SrawEffectSeqData *seq = lock_seq_data(in_data, seqH);
    if (seq) {
        *seq = SrawEffectSeqData{};
#ifdef SRAW_SOURCE_SETTINGS_MODE
        if (query_source_clip_metadata(in_data, seq)) {
            if (params && params[PARAM_WB_KELVIN]) {
                params[PARAM_WB_KELVIN]->u.fs_d.value = static_cast<PF_FpLong>(seq->clip_wb_kelvin);
                params[PARAM_WB_KELVIN]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            }
        }
#endif
        unlock_seq_data(in_data, seqH);
    }
    out_data->sequence_data = seqH;
    return PF_Err_NONE;
}

static PF_Err SequenceResetup(PF_InData *in_data, PF_OutData *out_data) {
    if (!in_data->sequence_data) {
        PF_Handle seqH = PF_NEW_HANDLE(sizeof(SrawEffectSeqData));
        if (!seqH) return PF_Err_OUT_OF_MEMORY;
        SrawEffectSeqData *seq = lock_seq_data(in_data, seqH);
        if (seq) {
            *seq = SrawEffectSeqData{};
            unlock_seq_data(in_data, seqH);
        }
        out_data->sequence_data = seqH;
    }
    return PF_Err_NONE;
}

static PF_Err SequenceSetdown(PF_InData *in_data, PF_OutData *out_data) {
    if (in_data && in_data->sequence_data) {
        PF_DISPOSE_HANDLE(in_data->sequence_data);
        in_data->sequence_data = nullptr;
        if (out_data) out_data->sequence_data = nullptr;
    }
    return PF_Err_NONE;
}

static PF_Err UpdateParamsUI(
    PF_InData *in_data,
    PF_OutData *out_data,
    PF_ParamDef *params[])
{
    if (!in_data || !in_data->pica_basicP || !params) return PF_Err_NONE;
    const void *puRaw = nullptr;
    if (in_data->pica_basicP->AcquireSuite(kPFParamUtilsSuite, kPFParamUtilsSuiteVersion3, &puRaw) != kSPNoError || !puRaw) {
        return PF_Err_NONE;
    }
    auto *pu = reinterpret_cast<const PF_ParamUtilsSuite3 *>(puRaw);

    bool custom_wb = (params[PARAM_WB_MODE]->u.pd.value == 2);
    auto set_disabled = [&](int idx, bool dis) {
        if (!params[idx]) return;
        PF_ParamDef copy = *params[idx];
        if (dis) copy.ui_flags |= PF_PUI_DISABLED;
        else     copy.ui_flags &= ~PF_PUI_DISABLED;
        pu->PF_UpdateParamUI(in_data->effect_ref, idx, &copy);
    };

    set_disabled(PARAM_WB_KELVIN, !custom_wb);
    set_disabled(PARAM_WB_TINT,   !custom_wb);

    bool lut_on = (params[PARAM_LUT_ENABLE]->u.bd.value != 0);
    set_disabled(PARAM_LUT_INTENSITY, !lut_on);

#ifdef SRAW_SOURCE_SETTINGS_MODE
    if (in_data->sequence_data) {
        uint32_t base_iso = 0U, shot_iso = 0U, shot_wb_k = 0U;
        SrawEffectSeqData *seq = lock_seq_data(in_data, in_data->sequence_data);
        if (seq) {
            if (seq->initialized == 0U || seq->clip_base_iso == 0U) {
                (void)query_source_clip_metadata(in_data, seq);
            }
            base_iso = seq->clip_base_iso
                           ? seq->clip_base_iso
                           : sraw::ClipInfo::infer_dual_base_iso(seq->clip_iso, seq->is_slog3 != 0U, 0U);
            shot_iso = seq->clip_iso ? seq->clip_iso : base_iso;
            shot_wb_k = seq->clip_wb_kelvin;
            unlock_seq_data(in_data, in_data->sequence_data);
        }
        if (base_iso > 0U && params[PARAM_TARGET_ISO]) {
            PF_ParamDef iso_copy = *params[PARAM_TARGET_ISO];
            if (shot_iso != base_iso) {
                std::snprintf(iso_copy.PF_DEF_NAME, sizeof(iso_copy.PF_DEF_NAME), "ISO (Shot %u / Base %u)", shot_iso, base_iso);
            } else {
                std::snprintf(iso_copy.PF_DEF_NAME, sizeof(iso_copy.PF_DEF_NAME), "ISO (Baked Base %u)", base_iso);
            }
            pu->PF_UpdateParamUI(in_data->effect_ref, PARAM_TARGET_ISO, &iso_copy);
        }
        if (shot_wb_k >= 2000U && shot_wb_k <= 12000U && params[PARAM_WB_MODE]) {
            PF_ParamDef wb_copy = *params[PARAM_WB_MODE];
            std::snprintf(wb_copy.PF_DEF_NAME, sizeof(wb_copy.PF_DEF_NAME), "White Balance (%uK)", shot_wb_k);
            pu->PF_UpdateParamUI(in_data->effect_ref, PARAM_WB_MODE, &wb_copy);
        }
    }
#endif

    in_data->pica_basicP->ReleaseSuite(kPFParamUtilsSuite, kPFParamUtilsSuiteVersion3);
    (void)out_data;
    return PF_Err_NONE;
}

#ifdef SRAW_SOURCE_SETTINGS_MODE
static void build_raw_settings_from_params(
    PF_InData *in_data,
    PF_ParamDef *params[],
    sraw::RawDecodeSettings &s)
{
    uint32_t base_k = 5500U;
    std::string lut_path;
    if (in_data && in_data->sequence_data) {
        SrawEffectSeqData *seq = lock_seq_data(in_data, in_data->sequence_data);
        if (seq) {
            if (seq->clip_wb_kelvin >= 2000U && seq->clip_wb_kelvin <= 12000U) {
                base_k = seq->clip_wb_kelvin;
            }
            if (seq->lut_path[0] != '\0') {
                lut_path.assign(seq->lut_path, ::strnlen(seq->lut_path, sizeof(seq->lut_path)));
            }
            unlock_seq_data(in_data, in_data->sequence_data);
        }
    }

    sraw::init_default_raw_settings(s, base_k);
    int cs_choice = std::clamp<int>(params[PARAM_COLOR_PROFILE]->u.pd.value, 1, 5);
    s.color_space = static_cast<uint32_t>(cs_choice - 1); // 0=Auto, 1=S-Cinetone, 2=S-Log3, 3=Linear, 4=Rec.709 Std

    int iso_choice = std::clamp<int>(params[PARAM_TARGET_ISO]->u.pd.value, 1, kNumIsoChoices);
    s.target_iso = kIsoTable[iso_choice - 1];

    s.exposure_ev        = static_cast<float>(params[PARAM_EXPOSURE_EV]->u.fs_d.value);
    s.use_as_shot_wb     = (params[PARAM_WB_MODE]->u.pd.value == 1) ? 1U : 0U;
    s.wb_kelvin          = static_cast<float>(params[PARAM_WB_KELVIN]->u.fs_d.value);
    s.wb_tint            = static_cast<float>(params[PARAM_WB_TINT]->u.fs_d.value);
    s.highlight_recovery = std::clamp(static_cast<float>(params[PARAM_HIGHLIGHT_REC]->u.fs_d.value) * 0.01f, 0.0f, 1.0f);
    s.contrast           = static_cast<float>(params[PARAM_CONTRAST]->u.fs_d.value);
    s.saturation         = static_cast<float>(params[PARAM_SATURATION]->u.fs_d.value);
    s.use_metal_gpu      = (params[PARAM_METAL_GPU]->u.bd.value != 0) ? 1U : 0U;
    s.lut_intensity      = std::clamp(static_cast<float>(params[PARAM_LUT_INTENSITY]->u.fs_d.value) * 0.01f, 0.0f, 1.0f);

    if (!lut_path.empty()) {
        std::strncpy(s.lut_path, lut_path.c_str(), sizeof(s.lut_path) - 1U);
        s.lut_enabled = (params[PARAM_LUT_ENABLE]->u.bd.value != 0) ? 1U : 0U;
    } else {
        s.lut_enabled = 0U;
    }

    // Deterministic content hash in revision guarantees instant Premiere PPixCache invalidation on any slider move
    s.revision = 1U;
    uint64_t h = sraw::fnv1a_64(reinterpret_cast<const uint8_t *>(&s), sizeof(s));
    s.revision = static_cast<uint32_t>((h ^ (h >> 32)) | 1ULL);
}

static PF_Err TranslateParamsToPrefs(
    PF_InData *in_data,
    PF_OutData * /*out_data*/,
    PF_ParamDef *params[],
    PF_TranslateParamsToPrefsExtra *extra)
{
    if (!extra) return PF_Err_BAD_CALLBACK_PARAM;
    if (extra->prefsPC == nullptr) {
        extra->prefs_sizeLu = static_cast<A_u_long>(sizeof(sraw::RawDecodeSettings));
        return PF_Err_NONE;
    }
    if (extra->prefs_sizeLu < static_cast<A_u_long>(sraw::kRawSettingsV1Bytes)) {
        return PF_Err_NONE;
    }

    sraw::RawDecodeSettings s{};
    build_raw_settings_from_params(in_data, params, s);
    if (extra->prefs_sizeLu < sizeof(sraw::RawDecodeSettings)) {
        s.version = 1U;
    }
    std::memcpy(extra->prefsPC, &s, std::min<size_t>(static_cast<size_t>(extra->prefs_sizeLu), sizeof(sraw::RawDecodeSettings)));
    return PF_Err_NONE;
}
#endif

static PF_Err UserChangedParam(
    PF_InData *in_data,
    PF_OutData *out_data,
    PF_ParamDef *params[],
    const PF_UserChangedParamExtra *extra)
{
    if (!extra || !params) return PF_Err_NONE;

    if (extra->param_index == PARAM_WB_PICKER) {
        const PF_Pixel8 c = params[PARAM_WB_PICKER]->u.cd.value;
        uint32_t base_k = 5500U;
        if (in_data && in_data->sequence_data) {
            SrawEffectSeqData *seq = lock_seq_data(in_data, in_data->sequence_data);
            if (seq) {
                if (seq->clip_wb_kelvin >= 2000U && seq->clip_wb_kelvin <= 12000U) base_k = seq->clip_wb_kelvin;
                unlock_seq_data(in_data, in_data->sequence_data);
            }
        }
        bool was_as_shot = (params[PARAM_WB_MODE]->u.pd.value == 1);
        float cur_k    = was_as_shot ? static_cast<float>(base_k) : static_cast<float>(params[PARAM_WB_KELVIN]->u.fs_d.value);
        float cur_tint = was_as_shot ? 0.0f : static_cast<float>(params[PARAM_WB_TINT]->u.fs_d.value);
        float new_k = cur_k, new_tint = cur_tint;
        neutralize_wb_from_rgb_sample(c.red, c.green, c.blue, cur_k, cur_tint, new_k, new_tint);

        params[PARAM_WB_MODE]->u.pd.value = 2; // Switch to Custom Kelvin & Tint
        params[PARAM_WB_MODE]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
        params[PARAM_WB_KELVIN]->u.fs_d.value = new_k;
        params[PARAM_WB_KELVIN]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
        params[PARAM_WB_TINT]->u.fs_d.value = new_tint;
        params[PARAM_WB_TINT]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;

        UpdateParamsUI(in_data, out_data, params);
        out_data->out_flags |= PF_OutFlag_FORCE_RERENDER;
        return PF_Err_NONE;
    }

    if (extra->param_index == PARAM_LUT_BROWSE) {
        std::string picked;
        if (prompt_for_cube_lut(picked) && in_data && in_data->sequence_data) {
            SrawEffectSeqData *seq = lock_seq_data(in_data, in_data->sequence_data);
            if (seq) {
                std::memset(seq->lut_path, 0, sizeof(seq->lut_path));
                std::strncpy(seq->lut_path, picked.c_str(), sizeof(seq->lut_path) - 1U);
                unlock_seq_data(in_data, in_data->sequence_data);
            }
            params[PARAM_LUT_ENABLE]->u.bd.value = TRUE;
            params[PARAM_LUT_ENABLE]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            UpdateParamsUI(in_data, out_data, params);
            out_data->out_flags |= PF_OutFlag_FORCE_RERENDER;
        }
        return PF_Err_NONE;
    }

#ifdef SRAW_SOURCE_SETTINGS_MODE
    if (extra->param_index == PARAM_OPEN_SCOPES && in_data && in_data->sequence_data) {
        std::string cpath;
        SrawEffectSeqData *seq = lock_seq_data(in_data, in_data->sequence_data);
        if (seq) {
            cpath.assign(seq->clip_path, ::strnlen(seq->clip_path, sizeof(seq->clip_path)));
            unlock_seq_data(in_data, in_data->sequence_data);
        }
        sraw::ClipInfo ci;
        if (!cpath.empty()) {
            int fd = ::open(cpath.c_str(), O_RDONLY);
            if (fd >= 0) {
                sraw::parse_sraw_clip(fd, cpath, ci);
                ::close(fd);
            }
        }
        if (!ci.valid) {
            ci.active_w = 4240U; ci.active_h = 2832U; ci.wb_kelvin = 5500U; ci.iso = 800U;
        }
        sraw::RawDecodeSettings working{};
        build_raw_settings_from_params(in_data, params, working);
        sraw::ColorOutputMode auto_m = ((ci.color_hint & 4U) != 0U) ? sraw::COLOR_SLOG3_SGAMUT3_CINE : sraw::COLOR_REC709_SCENE;
        auto sl = cpath.find_last_of("/\\");
        std::string disp = (sl == std::string::npos) ? cpath : cpath.substr(sl + 1);
        if (sraw::show_source_settings_dialog(disp.c_str(), cpath.c_str(), ci, auto_m, &working)) {
            params[PARAM_COLOR_PROFILE]->u.pd.value = static_cast<A_long>(std::min<uint32_t>(working.color_space, 4U) + 1U);
            params[PARAM_COLOR_PROFILE]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            int matched_iso_idx = 1;
            if (working.target_iso >= 50U) {
                for (int ii = 1; ii < kNumIsoChoices; ++ii) {
                    if (kIsoTable[ii] == working.target_iso) {
                        matched_iso_idx = ii + 1;
                        break;
                    }
                }
            }
            params[PARAM_TARGET_ISO]->u.pd.value = matched_iso_idx;
            params[PARAM_TARGET_ISO]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_EXPOSURE_EV]->u.fs_d.value = working.exposure_ev;
            params[PARAM_EXPOSURE_EV]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_WB_MODE]->u.pd.value = working.use_as_shot_wb ? 1 : 2;
            params[PARAM_WB_MODE]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_WB_KELVIN]->u.fs_d.value = working.wb_kelvin;
            params[PARAM_WB_KELVIN]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_WB_TINT]->u.fs_d.value = working.wb_tint;
            params[PARAM_WB_TINT]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_HIGHLIGHT_REC]->u.fs_d.value = working.highlight_recovery * 100.0f;
            params[PARAM_HIGHLIGHT_REC]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_CONTRAST]->u.fs_d.value = working.contrast;
            params[PARAM_CONTRAST]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_SATURATION]->u.fs_d.value = working.saturation;
            params[PARAM_SATURATION]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_METAL_GPU]->u.bd.value = working.use_metal_gpu ? TRUE : FALSE;
            params[PARAM_METAL_GPU]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_LUT_ENABLE]->u.bd.value = working.lut_enabled ? TRUE : FALSE;
            params[PARAM_LUT_ENABLE]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            params[PARAM_LUT_INTENSITY]->u.fs_d.value = working.lut_intensity * 100.0f;
            params[PARAM_LUT_INTENSITY]->uu.change_flags |= PF_ChangeFlag_CHANGED_VALUE;
            SrawEffectSeqData *seq2 = lock_seq_data(in_data, in_data->sequence_data);
            if (seq2) {
                std::memcpy(seq2->lut_path, working.lut_path, sizeof(seq2->lut_path));
                unlock_seq_data(in_data, in_data->sequence_data);
            }
            UpdateParamsUI(in_data, out_data, params);
            out_data->out_flags |= PF_OutFlag_FORCE_RERENDER;
        }
        return PF_Err_NONE;
    }
#endif

    if (extra->param_index == PARAM_WB_MODE || extra->param_index == PARAM_LUT_ENABLE) {
        UpdateParamsUI(in_data, out_data, params);
    }
    return PF_Err_NONE;
}

#ifndef SRAW_SOURCE_SETTINGS_MODE
static inline float rec709_to_linear(float v) {
    if (v <= 0.0f) return 0.0f;
    if (v < 0.08124285829863516f) return v * (1.0f / 4.5f);
    return std::pow((v + 0.0992968268f) * (1.0f / 1.0992968268f), 1.0f / 0.45f);
}
#endif

// 32-bit float / 16bpc / 8bpc real-time timeline grading for SRAWControls.plugin
static PF_Err Render(
    PF_InData *in_data,
    PF_OutData * /*out_data*/,
    PF_ParamDef *params[],
    PF_LayerDef *output)
{
    if (!in_data || !params || !params[0] || !output) return PF_Err_NONE;
    PF_LayerDef *src = &params[0]->u.ld;
    const int w = output->width;
    const int h = output->height;
    if (w <= 0 || h <= 0 || !src->data || !output->data) return PF_Err_NONE;

#ifdef SRAW_SOURCE_SETTINGS_MODE
    // Source Settings effect delegates frame rendering straight to SRAWImporter; if ever invoked directly, pass-through cleanly.
    const size_t copy_rb = std::min<size_t>(std::abs(src->rowbytes), std::abs(output->rowbytes));
    for (int y = 0; y < h; ++y) {
        std::memcpy(reinterpret_cast<uint8_t *>(output->data) + static_cast<int64_t>(y) * output->rowbytes,
                    reinterpret_cast<const uint8_t *>(src->data) + static_cast<int64_t>(y) * src->rowbytes,
                    copy_rb);
    }
    return PF_Err_NONE;
#else
    int xform = std::clamp<int>(params[PARAM_PROFILE_TRANSFORM]->u.pd.value, 1, 5);
    int base_iso_idx = std::clamp<int>(params[PARAM_SHOT_BASE_ISO]->u.pd.value, 1, kNumBaseIsoChoices);
    int tgt_iso_idx  = std::clamp<int>(params[PARAM_TARGET_ISO]->u.pd.value, 1, kNumIsoChoices);
    uint32_t base_iso = kBaseIsoTable[base_iso_idx - 1];
    if (base_iso == 0U) {
        // Auto (Baked From SRAW): S-Log3 input transforms (2, 3) use Sony S-Log3 Base ISO 800; Rec.709 / S-Cinetone use Base ISO 640
        base_iso = (xform == 2 || xform == 3) ? 800U : 640U;
    }
    uint32_t tgt_iso  = kIsoTable[tgt_iso_idx - 1];
    float iso_gain    = (tgt_iso >= 50U && base_iso >= 50U) ? (static_cast<float>(tgt_iso) / static_cast<float>(base_iso)) : 1.0f;

    float ev = static_cast<float>(params[PARAM_EXPOSURE_EV]->u.fs_d.value);
    float exp_gain = iso_gain * std::exp2(std::clamp(ev, -6.0f, 6.0f));

    bool custom_wb = (params[PARAM_WB_MODE]->u.pd.value == 2);
    float rg = 1.0f, gg = 1.0f, bg = 1.0f;
    if (custom_wb) {
        float r0, g0, b0, r1, g1, b1;
        sraw::compute_wb_gains(5500.0f, r0, g0, b0);
        sraw::compute_wb_gains(static_cast<float>(params[PARAM_WB_KELVIN]->u.fs_d.value), r1, g1, b1);
        float tint_g = std::exp2(-static_cast<float>(params[PARAM_WB_TINT]->u.fs_d.value) / 300.0f);
        rg = (r1 / std::max(0.01f, r0)) / tint_g;
        bg = (b1 / std::max(0.01f, b0)) / tint_g;
    }

    float hl_roll    = std::clamp(static_cast<float>(params[PARAM_HIGHLIGHT_ROLLOFF]->u.fs_d.value) * 0.01f, 0.0f, 1.0f);
    float contrast   = static_cast<float>(params[PARAM_CONTRAST]->u.fs_d.value);
    float saturation = static_cast<float>(params[PARAM_SATURATION]->u.fs_d.value);
    float lut_mix    = (params[PARAM_LUT_ENABLE]->u.bd.value != 0)
                         ? std::clamp(static_cast<float>(params[PARAM_LUT_INTENSITY]->u.fs_d.value) * 0.01f, 0.0f, 1.0f)
                         : 0.0f;

    std::shared_ptr<const sraw::CubeLut3D> lut3d;
    if (lut_mix > 0.0f && in_data->sequence_data) {
        sraw::RawDecodeSettings lset{};
        SrawEffectSeqData *seq = lock_seq_data(in_data, in_data->sequence_data);
        if (seq) {
            std::memcpy(lset.lut_path, seq->lut_path, sizeof(lset.lut_path));
            unlock_seq_data(in_data, in_data->sequence_data);
        }
        if (lset.lut_path[0] != '\0') {
            lset.lut_enabled   = 1U;
            lset.lut_intensity = lut_mix;
            lut3d = sraw::get_cached_cube_lut(&lset);
        }
    }

    // S-Gamut3.Cine -> Rec.709 CIE 1931 D65 matrix (rows sum to 1.000)
    static constexpr float kSG3To709[9] = {
         1.6276f, -0.5372f, -0.0904f,
        -0.1811f,  1.4018f, -0.2207f,
         0.0156f, -0.3519f,  1.3363f
    };

    auto grade_rgb = [&](float &r, float &g, float &b) {
        bool input_is_slog3 = (xform == 2 || xform == 3);
        float rl = input_is_slog3 ? sraw::slog3_to_linear(r) : rec709_to_linear(r);
        float gl = input_is_slog3 ? sraw::slog3_to_linear(g) : rec709_to_linear(g);
        float bl = input_is_slog3 ? sraw::slog3_to_linear(b) : rec709_to_linear(b);

        rl *= rg * exp_gain;
        gl *= gg * exp_gain;
        bl *= bg * exp_gain;

        if (input_is_slog3) {
            float nr = kSG3To709[0] * rl + kSG3To709[1] * gl + kSG3To709[2] * bl;
            float ng = kSG3To709[3] * rl + kSG3To709[4] * gl + kSG3To709[5] * bl;
            float nb = kSG3To709[6] * rl + kSG3To709[7] * gl + kSG3To709[8] * bl;
            rl = std::max(0.0f, nr);
            gl = std::max(0.0f, ng);
            bl = std::max(0.0f, nb);
        }

        if (hl_roll > 0.01f && xform != 5) {
            auto roll = [hl_roll](float v) -> float {
                if (v <= 0.65f) return v;
                float comp = (v * (1.0f + 0.14f * v)) / (1.0f + 0.86f * v);
                return v + (comp - v) * hl_roll;
            };
            rl = roll(rl); gl = roll(gl); bl = roll(bl);
        }

        sraw::apply_grade_contrast_sat(rl, gl, bl, contrast, saturation, 0.18f);

        if (xform == 2 || xform == 4) {
            r = sraw::linear_to_scinetone(rl);
            g = sraw::linear_to_scinetone(gl);
            b = sraw::linear_to_scinetone(bl);
        } else if (xform == 5) {
            r = sraw::linear_to_slog3(std::max(0.0f, rl));
            g = sraw::linear_to_slog3(std::max(0.0f, gl));
            b = sraw::linear_to_slog3(std::max(0.0f, bl));
        } else {
            r = sraw::linear_to_rec709_soft(rl);
            g = sraw::linear_to_rec709_soft(gl);
            b = sraw::linear_to_rec709_soft(bl);
        }

        if (lut3d && lut_mix > 0.0f) {
            lut3d->sample_trilinear(r, g, b, lut_mix, r, g, b);
        }
    };

    bool is_pr_bgra_32f = false;
    bool is_pr_bgra_8u  = false;
    if (in_data->appl_id == 'PrMr' && in_data->pica_basicP) {
        const void *pfRaw = nullptr;
        if (in_data->pica_basicP->AcquireSuite(kPFPixelFormatSuite, kPFPixelFormatSuiteVersion1, &pfRaw) == kSPNoError && pfRaw) {
            auto *pfs = reinterpret_cast<const PF_PixelFormatSuite1 *>(pfRaw);
            PrPixelFormat pf = PrPixelFormat_Invalid;
            if (pfs->GetPixelFormat(output, &pf) == PF_Err_NONE) {
                is_pr_bgra_32f = (pf == PrPixelFormat_BGRA_4444_32f || pf == PrPixelFormat_BGRA_4444_32f_Linear);
                is_pr_bgra_8u  = (pf == PrPixelFormat_BGRA_4444_8u);
            }
            in_data->pica_basicP->ReleaseSuite(kPFPixelFormatSuite, kPFPixelFormatSuiteVersion1);
        }
    }
    const bool is_ae_16bpc = (!is_pr_bgra_32f && !is_pr_bgra_8u && PF_WORLD_IS_DEEP(output));

    auto process_row = [&](int y) {
        const uint8_t *srow = reinterpret_cast<const uint8_t *>(src->data) + static_cast<int64_t>(y) * src->rowbytes;
        uint8_t       *drow = reinterpret_cast<uint8_t *>(output->data) + static_cast<int64_t>(y) * output->rowbytes;

        if (is_pr_bgra_32f) {
            const float *sf = reinterpret_cast<const float *>(srow);
            float       *df = reinterpret_cast<float *>(drow);
            for (int x = 0; x < w; ++x) {
                float b = sf[x * 4 + 0];
                float g = sf[x * 4 + 1];
                float r = sf[x * 4 + 2];
                float a = sf[x * 4 + 3];
                grade_rgb(r, g, b);
                df[x * 4 + 0] = b;
                df[x * 4 + 1] = g;
                df[x * 4 + 2] = r;
                df[x * 4 + 3] = a;
            }
        } else if (is_pr_bgra_8u) {
            for (int x = 0; x < w; ++x) {
                float b = static_cast<float>(srow[x * 4 + 0]) * (1.0f / 255.0f);
                float g = static_cast<float>(srow[x * 4 + 1]) * (1.0f / 255.0f);
                float r = static_cast<float>(srow[x * 4 + 2]) * (1.0f / 255.0f);
                uint8_t a = srow[x * 4 + 3];
                grade_rgb(r, g, b);
                drow[x * 4 + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(b * 255.0f + 0.5f), 0, 255));
                drow[x * 4 + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(g * 255.0f + 0.5f), 0, 255));
                drow[x * 4 + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(r * 255.0f + 0.5f), 0, 255));
                drow[x * 4 + 3] = a;
            }
        } else if (is_ae_16bpc) {
            const auto *sp = reinterpret_cast<const PF_Pixel16 *>(srow);
            auto       *dp = reinterpret_cast<PF_Pixel16 *>(drow);
            for (int x = 0; x < w; ++x) {
                float r = static_cast<float>(sp[x].red)   * (1.0f / 32768.0f);
                float g = static_cast<float>(sp[x].green) * (1.0f / 32768.0f);
                float b = static_cast<float>(sp[x].blue)  * (1.0f / 32768.0f);
                grade_rgb(r, g, b);
                dp[x].alpha = sp[x].alpha;
                dp[x].red   = static_cast<A_u_short>(std::clamp(static_cast<int>(r * 32768.0f + 0.5f), 0, 32768));
                dp[x].green = static_cast<A_u_short>(std::clamp(static_cast<int>(g * 32768.0f + 0.5f), 0, 32768));
                dp[x].blue  = static_cast<A_u_short>(std::clamp(static_cast<int>(b * 32768.0f + 0.5f), 0, 32768));
            }
        } else {
            // After Effects 8bpc ARGB PF_Pixel8
            const auto *sp = reinterpret_cast<const PF_Pixel8 *>(srow);
            auto       *dp = reinterpret_cast<PF_Pixel8 *>(drow);
            for (int x = 0; x < w; ++x) {
                float r = static_cast<float>(sp[x].red)   * (1.0f / 255.0f);
                float g = static_cast<float>(sp[x].green) * (1.0f / 255.0f);
                float b = static_cast<float>(sp[x].blue)  * (1.0f / 255.0f);
                grade_rgb(r, g, b);
                dp[x].alpha = sp[x].alpha;
                dp[x].red   = static_cast<A_u_char>(std::clamp(static_cast<int>(r * 255.0f + 0.5f), 0, 255));
                dp[x].green = static_cast<A_u_char>(std::clamp(static_cast<int>(g * 255.0f + 0.5f), 0, 255));
                dp[x].blue  = static_cast<A_u_char>(std::clamp(static_cast<int>(b * 255.0f + 0.5f), 0, 255));
            }
        }
    };

#ifdef __APPLE__
    dispatch_apply(static_cast<size_t>(h), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t y) {
        process_row(static_cast<int>(y));
    });
#else
    for (int y = 0; y < h; ++y) process_row(y);
#endif
    return PF_Err_NONE;
#endif
}

} // namespace

extern "C" __attribute__((visibility("default"))) PF_Err EffectMain(
    PF_Cmd cmd,
    PF_InData *in_data,
    PF_OutData *out_data,
    PF_ParamDef *params[],
    PF_LayerDef *output,
    void *extra)
{
    switch (cmd) {
        case PF_Cmd_GLOBAL_SETUP:
            return GlobalSetup(in_data, out_data, params, output);
        case PF_Cmd_GLOBAL_SETDOWN:
            return PF_Err_NONE;
        case PF_Cmd_PARAMS_SETUP:
            return ParamsSetup(in_data, out_data, params, output);
        case PF_Cmd_SEQUENCE_SETUP:
            return SequenceSetup(in_data, out_data, params);
        case PF_Cmd_SEQUENCE_RESETUP:
            return SequenceResetup(in_data, out_data);
        case PF_Cmd_SEQUENCE_FLATTEN:
            return PF_Err_NONE; // SrawEffectSeqData is already a flat POD struct
        case PF_Cmd_SEQUENCE_SETDOWN:
            return SequenceSetdown(in_data, out_data);
        case PF_Cmd_UPDATE_PARAMS_UI:
            return UpdateParamsUI(in_data, out_data, params);
        case PF_Cmd_USER_CHANGED_PARAM:
            return UserChangedParam(in_data, out_data, params, static_cast<const PF_UserChangedParamExtra *>(extra));
#ifdef SRAW_SOURCE_SETTINGS_MODE
        case PF_Cmd_TRANSLATE_PARAMS_TO_PREFS:
            return TranslateParamsToPrefs(in_data, out_data, params, static_cast<PF_TranslateParamsToPrefsExtra *>(extra));
#endif
        case PF_Cmd_RENDER:
            return Render(in_data, out_data, params, output);
        default:
            return PF_Err_NONE;
    }
}
