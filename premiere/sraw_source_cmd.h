#pragma once
/*
 * sraw_source_cmd.h — Handshake packet exchanged between SRAWSourceSettings.plugin
 * (PF_SourceSettingsSuite::PerformSourceSettingsCommand) and SRAWImporter.bundle
 * (imPerformSourceSettingsCommand) to bind Premiere Pro's dockable Effect Controls
 * "Source" tab directly to 12-bit Bayer Metal GPU decoding.
 */

#include "sraw_codec.h"

namespace sraw {

static constexpr uint32_t kSourceCmdMagic = 0x53525743U; // 'SRWC' LE
static constexpr const char *kSourceSettingsMatchName     = "A7S3.SRAWSourceSettings";
static constexpr const char *kTimelineControlsMatchName   = "A7S3.SRAWControls";

enum SourceCommandOp : uint32_t {
    SRC_CMD_QUERY_CLIP_DEFAULTS = 1U,
};

struct SourceSettingsCommandPacket {
    uint32_t          magic               = kSourceCmdMagic;
    uint32_t          op                  = SRC_CMD_QUERY_CLIP_DEFAULTS;
    uint32_t          clip_wb_kelvin      = 5500U;
    uint32_t          clip_iso            = 800U;
    uint32_t          clip_base_iso       = 800U;
    uint32_t          clip_exposure_index = 800U;
    uint32_t          is_slog3            = 0U;
    uint32_t          raw_fmt             = 7U;
    uint32_t          active_w            = 4240U;
    uint32_t          active_h            = 2832U;
    char              clip_path[1024]     = {0};
    RawDecodeSettings default_prefs{};
};

} // namespace sraw
