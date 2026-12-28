#pragma once
/*
 * sraw_metal_ui.h — Apple Metal GPU Compute Bayer Demosaicing + Color Pipeline
 * and Native macOS AppKit "Source Settings..." Modal Panel for Premiere Pro.
 */

#include "sraw_codec.h"

namespace sraw {

bool metal_is_available();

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
    uint32_t clip_iso = 800U);

bool show_source_settings_dialog(
    const char *clip_display_name,
    const char *clip_file_path,
    const ClipInfo &clip,
    ColorOutputMode auto_detected_mode,
    RawDecodeSettings *io_settings);

} // namespace sraw
