#pragma once
#include <stdint.h>

// Universal 34-language Sony UXC bank 0x00e3 in-place string patcher for A7S III FW 5.01.
//
// Bank 0x00e3 layout across all 34 /usr/share/app/string_*_f.uxc packs:
//   - Header [0..3]  = "uxc\x07" (0x75, 0x78, 0x63, 0x07)
//   - Header [8..9]  = 0x0008 (<256 KB 16-bit word-offset index) or 0x000f (>256 KB extended index)
//   - Header [10..11]= 0x00e3 (bank ID)
//   - First string record { 0x601d, 0x1c, 0x1e } is 4-byte aligned in [0x1f00 .. 0x3400].
//   - Records are sequential 4-byte-aligned { uint16_t str_id, 0x1c, 0x1e } + UTF-8 string + 0x00 padding,
//     ending at str_id 0x6fb3 (max offset < 0x58000).
//   - Patching strings in-place within each record's existing 4-byte-aligned capacity preserves every
//     record offset in the file, keeping the 0x08/0x0f header index table 100% valid across all 34 languages.
//   - Sparse delta packs (e.g. string_canadianfrench_f.uxc, where unoverridden entries are 4 zero bytes)
//     are skipped when raw[0] == 0 && cap <= 4 so libObj.so falls back natively to the patched base pack.

typedef int (*UxcSafeReadFn)(uint64_t addr, void *out, uint32_t len);
typedef void (*UxcMakeWritableFn)(uint64_t addr, uint32_t len);

struct UxcLabelSpec {
    uint16_t    str_id;
    const char *full_text;
    const char *compact_text;
};

static const UxcLabelSpec kUxcMultilangSpecs[] = {
    // 12-bit SRAW Video menu (repurposed Video Light Mode leaf 0x476)
    { 0x6253U,
      "12-bit SRAW Video",
      "12-bit SRAW" },
    { 0x6255U,
      "Auto: SRAW HQ on CFexpress, SRAW LT on SD (+MP4).",
      "Auto: SRAW HQ (CFexpress) / LT (SD)." },
    { 0x6256U,
      "Records normal Sony XAVC MP4 video on the Movie REC button.",
      "Records normal Sony XAVC MP4 video on the Movie REC button." },
    { 0x6257U,
      "12-bit SRAW LT + MP4 (~70 MB/s): 4240x2832 RAW + native camera playback.",
      "12-bit SRAW LT + MP4 (~70 MB/s): 4240x2832 RAW for V60/V90 SD." },
    { 0x6258U,
      "12-bit SRAW HQ + MP4 (~293 MB/s): 1:1 RDC6 Bayer + native playback (CFexpress Type A).",
      "12-bit SRAW HQ + MP4 (~293 MB/s): 1:1 12-bit RDC6 Bayer (CFexpress A)." },
    { 0x625aU,
      "Off (MP4)",
      "Off (MP4)" },
    { 0x625cU,
      "SRAW LT",
      "SRAW LT" },
    { 0x625eU,
      "SRAW HQ",
      "SRAW HQ" },

    // Exposure Assist menu (leaf 0x43e) & native Custom Key (0x59e / 0x5b4)
    { 0x63c7U,
      "Turns off False Color and Luma Waveform exposure tools.",
      "Turns off False Color and Luma Waveform exposure tools." },
    { 0x63c8U,
      "Live ARRI False Color / Luma Waveform. Assignable to any Custom Key.",
      "Live ARRI False Color / Waveform (Custom Key support)." },
    { 0x63c9U,
      "\xee\x99\xa4" "Exposure Assist",
      "\xee\x99\xa4" "Exposure Assist" },

    // 1993 DOOM (E1M1) Easter egg (repurposed Display File Name leaf 0x442)
    { 0x6531U,
      "Launches classic 1993 DOOM (E1M1: Hangar) with music & sound effects.",
      "Launches classic 1993 DOOM (E1M1: Hangar) with music & sound effects." },
    { 0x6532U,
      "Exits DOOM overlay and returns to normal camera display.",
      "Exits DOOM overlay and restores normal camera view." },
    { 0x6533U,
      "Launches classic 1993 DOOM (E1M1: Hangar) on camera screen.",
      "Launches classic 1993 DOOM (E1M1) on screen." },
    { 0x6534U,
      "\xee\x99\xa0" "1993 DOOM (E1M1)",
      "\xee\x99\xa0" "1993 DOOM" },
    { 0x6535U,
      "\xee\x82\x8b" "1993 DOOM (E1M1)",
      "\xee\x82\x8b" "1993 DOOM" },

    // Exposure Assist option labels & guide
    { 0x6c6dU,
      "False Color",
      "False Color" },
    { 0x6c6eU,
      "Waveform",
      "Waveform" },
    { 0x6c70U,
      "FC + Waveform",
      "FC + Waveform" },
    { 0x6c72U,
      "Live ARRI False Color & Luma Waveform (S-Log3 / Rec.709). Assignable to any Custom Key.",
      "Live ARRI False Color & Luma Waveform (S-Log3 / Rec.709, Custom Key)." },

    // Open Gate 3:2 Recording & De-Squeeze labels / tooltips
    { 0x6de1U,
      "Switches between Full-Frame 3:2 Open Gate (4240x2826 -> 3840x2560) and standard 16:9 4K movie recording.",
      "Switches Full-Frame 3:2 Open Gate (3840x2560) and standard 16:9 4K (3840x2160) video." },
    { 0x6de2U,
      "Records Full-Frame 3:2 Open Gate (4240x2826 sensor -> 3840x2560 MP4, 1:1 SAR).",
      "Records Full-Frame 3:2 Open Gate (3840x2560, 1:1 SAR)." },
    { 0x6de7U,
      "Sets Full-Frame 3:2 Open Gate (4240x2826 -> 3840x2560, 1:1 SAR) or standard 16:9 4K movie recording.",
      "Sets Full-Frame 3:2 Open Gate (3840x2560) or standard 16:9 4K (3840x2160) video." },
    { 0x6de9U,
      "Records standard 16:9 4K movie format (4240x2385 sensor -> 3840x2160 MP4, SAR 1:1).",
      "Records standard 16:9 4K movie format (3840x2160 MP4)." },
    { 0x6e1bU,
      "2.0x",
      "2.0x" },
    { 0x6e1eU,
      "Open Gate 3:2 3840x2560",
      "Open Gate 3:2" },

    // Exposure Assist Custom Key label & tooltip
    { 0x6e66U,
      "Cycles Exposure Assist: Off -> False Color -> Waveform -> FC+Waveform.",
      "Cycles Exposure Assist: Off, False Color, Waveform, Both." },
    { 0x6e69U,
      "Exposure Assist",
      "Exposure Assist" },
};

static inline uint32_t uxc_cstr_len(const char *s) {
    uint32_t n = 0;
    while (s[n]) ++n;
    return n;
}

static inline int uxc_read_bytes(
    const uint8_t *base, uint32_t buf_len, uint32_t off, void *out, uint32_t len, UxcSafeReadFn safe_read)
{
    if (buf_len != 0U && (off > buf_len || len > buf_len - off)) return 0;
    if (safe_read) {
        return safe_read((uint64_t)(uintptr_t)(base + off), out, len);
    }
    uint8_t *dst = reinterpret_cast<uint8_t *>(out);
    for (uint32_t i = 0; i < len; ++i) dst[i] = base[off + i];
    return 1;
}

static inline uint32_t uxc_patch_bank_00e3(
    uint8_t *buf, uint32_t buf_len, UxcSafeReadFn safe_read, UxcMakeWritableFn make_writable)
{
    if (!buf) return 0U;
    uint8_t hdr[16];
    if (!uxc_read_bytes(buf, buf_len, 0U, hdr, 16U, safe_read)) return 0U;
    if (hdr[0] != 0x75U || hdr[1] != 0x78U || hdr[2] != 0x63U || hdr[3] != 0x07U) return 0U;
    if ((hdr[8] != 0x08U && hdr[8] != 0x0fU) || hdr[9] != 0x00U) return 0U;
    if (hdr[10] != 0xe3U || hdr[11] != 0x00U) return 0U;

    const uint32_t max_scan_ceil = (buf_len != 0U && buf_len < 0x58000U) ? buf_len : 0x58000U;
    if (max_scan_ceil < 0x2000U) return 0U;

    // Locate first string record { 0x601d, 0x1c, 0x1e } in [0x1f00 .. 0x3400]
    uint32_t pos_601d = 0U;
    uint32_t search_hi = (max_scan_ceil < 0x3400U) ? max_scan_ceil : 0x3400U;
    for (uint32_t off = 0x1f00U; off + 8U <= search_hi; off += 4U) {
        uint8_t w[4];
        if (!uxc_read_bytes(buf, buf_len, off, w, 4U, safe_read)) return 0U;
        if (w[0] == 0x1dU && w[1] == 0x60U && w[2] == 0x1cU && w[3] == 0x1eU) {
            pos_601d = off;
            break;
        }
    }
    if (pos_601d == 0U) return 0U;

    const uint32_t num_specs = (uint32_t)(sizeof(kUxcMultilangSpecs) / sizeof(kUxcMultilangSpecs[0]));
    uint32_t spec_idx = 0U;
    uint32_t patched_cnt = 0U;
    uint32_t off = pos_601d;

    while (spec_idx < num_specs && off + 8U <= max_scan_ceil) {
        uint8_t rh[8];
        if (!uxc_read_bytes(buf, buf_len, off, rh, 8U, safe_read)) break;
        if (rh[2] != 0x1cU || rh[3] != 0x1eU) break;
        uint16_t sid = (uint16_t)rh[0] | ((uint16_t)rh[1] << 8);
        if (sid > 0x6e69U || sid >= 0x6fb3U) break;

        // Scan forward for null terminator + 4-byte-aligned zero padding to next { nsid, 0x1c, 0x1e }
        uint32_t p = off + 4U;
        int found_nul = 0;
        if (rh[4] == 0U || rh[5] == 0U || rh[6] == 0U || rh[7] == 0U) {
            for (uint32_t k = 4U; k < 8U; ++k) {
                if (rh[k] == 0U) {
                    p = off + k;
                    found_nul = 1;
                    break;
                }
            }
        } else {
            p = off + 8U;
            while (p + 4U <= max_scan_ceil) {
                uint8_t cw[4];
                if (!uxc_read_bytes(buf, buf_len, p, cw, 4U, safe_read)) break;
                if (cw[0] == 0U) { found_nul = 1; break; }
                if (cw[1] == 0U) { p += 1U; found_nul = 1; break; }
                if (cw[2] == 0U) { p += 2U; found_nul = 1; break; }
                if (cw[3] == 0U) { p += 3U; found_nul = 1; break; }
                p += 4U;
            }
        }
        if (!found_nul) break;

        uint32_t nxt = (p + 4U) & ~3U;
        int found_nxt = 0;
        while (nxt + 4U <= max_scan_ceil) {
            uint8_t nh[4];
            if (!uxc_read_bytes(buf, buf_len, nxt, nh, 4U, safe_read)) break;
            if (nh[0] == 0U && nh[1] == 0U && nh[2] == 0U && nh[3] == 0U) {
                nxt += 4U;
                continue;
            }
            uint16_t nsid = (uint16_t)nh[0] | ((uint16_t)nh[1] << 8);
            if (nh[2] == 0x1cU && nh[3] == 0x1eU && nsid > sid && nsid <= 0x6fb3U) {
                found_nxt = 1;
            }
            break;
        }
        if (!found_nxt || nxt <= off + 4U) break;

        uint32_t cap = nxt - (off + 4U);

        while (spec_idx < num_specs && kUxcMultilangSpecs[spec_idx].str_id < sid) {
            ++spec_idx;
        }
        if (spec_idx < num_specs && kUxcMultilangSpecs[spec_idx].str_id == sid) {
            // Preserve sparse delta packs (e.g. Canadian French where unoverridden entries are 4 zero bytes)
            if (!(rh[4] == 0U && cap <= 4U)) {
                const UxcLabelSpec &sp = kUxcMultilangSpecs[spec_idx];
                uint32_t full_len = uxc_cstr_len(sp.full_text);
                uint32_t comp_len = uxc_cstr_len(sp.compact_text);
                const char *chosen = 0;
                uint32_t chosen_len = 0U;
                if (full_len + 1U <= cap) {
                    chosen = sp.full_text;
                    chosen_len = full_len;
                } else if (comp_len + 1U <= cap) {
                    chosen = sp.compact_text;
                    chosen_len = comp_len;
                }
                if (chosen) {
                    // Check if already identical in RAM so periodic ticks perform zero mprotect/writes
                    int same = 1;
                    for (uint32_t i = 0; i <= chosen_len; ++i) {
                        uint8_t cb = 0;
                        if (!uxc_read_bytes(buf, buf_len, off + 4U + i, &cb, 1U, safe_read) ||
                            cb != (uint8_t)chosen[i]) {
                            same = 0;
                            break;
                        }
                    }
                    if (!same) {
                        if (make_writable) {
                            make_writable((uint64_t)(uintptr_t)(buf + off + 4U), cap);
                        }
                        for (uint32_t i = 0; i < cap; ++i) {
                            buf[off + 4U + i] = (i < chosen_len) ? (uint8_t)chosen[i] : 0U;
                        }
                    }
                    ++patched_cnt;
                }
            }
            ++spec_idx;
        }

        off = nxt;
    }

    return patched_cnt;
}
