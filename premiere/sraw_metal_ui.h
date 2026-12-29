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

// Full GPU pipeline: 8-slot Metal Bayer LRU cache + Metal GPU Bayer unpack (RDC4/RDC5/RDC6/RDC7/RAW16)
// + Zero-Copy output buffer mapping (skips disk pread & unpack completely on cache hit!).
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
    uint32_t clip_iso = 800U);

// Unpack compressed .SRAW frame directly into the 12-slot Metal GPU Bayer LRU cache (for background read-ahead prefetch)
bool metal_prefetch_bayer_to_cache(
    int fd,
    uint64_t payload_file_off,
    uint32_t payload_len,
    uint32_t raw_fmt,
    uint64_t bayer_cache_key,
    uint32_t width,
    uint32_t height);

// Unpack compressed .SRAW frame directly on Apple Metal GPU into out_bayer (for parity verification & benchmarks)
bool metal_unpack_bayer_u16(
    const uint8_t *payload,
    size_t payload_len,
    uint32_t width,
    uint32_t height,
    uint32_t raw_fmt,
    uint16_t *out_bayer);

bool show_source_settings_dialog(
    const char *clip_display_name,
    const char *clip_file_path,
    const ClipInfo &clip,
    ColorOutputMode auto_detected_mode,
    RawDecodeSettings *io_settings);

} // namespace sraw
