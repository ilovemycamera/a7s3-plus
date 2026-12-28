#ifndef A7S3_EXPOSURE_ASSIST_CORE_H
#define A7S3_EXPOSURE_ASSIST_CORE_H

#include <stdint.h>

namespace exposure_assist {

enum AssistMode : uint32_t {
    ASSIST_OFF         = 0U,
    ASSIST_FALSE_COLOR = 1U,
    ASSIST_WAVEFORM    = 2U,
    ASSIST_BOTH        = 3U,
};

// Sony FBRM pixel format: 16-bit RGBA4444 (R=[15:12], G=[11:8], B=[7:4], A=[3:0])
static inline uint16_t rgba4444(uint8_t r4, uint8_t g4, uint8_t b4, uint8_t a4) {
    return (uint16_t)(((uint16_t)(r4 & 0xf) << 12) |
                      ((uint16_t)(g4 & 0xf) << 8)  |
                      ((uint16_t)(b4 & 0xf) << 4)  |
                      ((uint16_t)(a4 & 0xf)));
}

// Convert 8-bit luma Y from Sony SendStdYcPin UYVY to IRE:
// - Rec.709 / PP Off (slog3 == 0): Sony outputs 0 at black and clips 100% white at Y=235 (255 = 109% superwhite, matching Sony Zebra).
// - S-Log3 (slog3 != 0): Sony 10-bit->8-bit full-range code table (18% gray Y=105 -> 41%, +1 stop skin Y=133 -> 52%, clip Y=240 -> 94%).
static inline int y8_to_ire(uint8_t y, int slog3 = 1) {
    if (slog3) {
        return ((int)y * 100 + 127) / 255;
    }
    return ((int)y * 100 + 117) / 235;
}

// Extract 8-bit Y luma plane from Sony UYVY 4:2:2 buffer (U0 Y0 V0 Y1 -> odd bytes).
static inline void extract_uyvy_y(uint8_t *dst_y, const uint8_t *src_uyvy, int count_px) {
    for (int i = 0; i < count_px; ++i) {
        dst_y[i] = src_uyvy[i * 2 + 1];
    }
}

// Build 256-entry RGBA4444 ARRI False Color LUT.
// slog3 != 0 uses Sony S-Log3 calibration (18% gray = 41% IRE, +1 stop skin = 52% IRE, clip = 94% IRE).
// slog3 == 0 uses Rec.709 / PP Off calibration (0..235 -> 0..100% IRE, middle gray = 45%, skin = 58%, clip >= 97%).
static inline void build_false_color_lut(uint16_t lut[256], int slog3) {
    for (int y = 0; y < 256; ++y) {
        int ire = y8_to_ire((uint8_t)y, slog3);
        uint8_t g4 = (uint8_t)((y >> 4) & 0xf);
        if (slog3) {
            if (ire < 4)        lut[y] = rgba4444(6, 0, 12, 15);   // Deep Purple: crushed shadow
            else if (ire < 10)  lut[y] = rgba4444(1, 4, 15, 15);   // Royal Blue: near black
            else if (ire >= 38 && ire <= 43) lut[y] = rgba4444(2, 13, 3, 15);  // ARRI Green: 41% IRE (18% gray)
            else if (ire >= 50 && ire <= 56) lut[y] = rgba4444(15, 7, 10, 15); // ARRI Pink: 52% IRE (+1 stop skin)
            else if (ire >= 88 && ire < 93)  lut[y] = rgba4444(15, 14, 1, 15); // Yellow: near S-Log3 clip
            else if (ire >= 93)              lut[y] = rgba4444(15, 1, 1, 15);  // Red: S-Log3 94% clip
            else                             lut[y] = rgba4444(g4, g4, g4, 15);// Neutral grayscale
        } else {
            if (ire < 3)        lut[y] = rgba4444(6, 0, 12, 15);   // Deep Purple: black clip
            else if (ire < 7)   lut[y] = rgba4444(1, 4, 15, 15);   // Royal Blue: near black
            else if (ire >= 42 && ire <= 48) lut[y] = rgba4444(2, 13, 3, 15);  // ARRI Green: middle gray (45%)
            else if (ire >= 54 && ire <= 62) lut[y] = rgba4444(15, 7, 10, 15); // ARRI Pink: skin tone (58%)
            else if (ire >= 92 && ire < 97)  lut[y] = rgba4444(15, 14, 1, 15); // Yellow: near clip
            else if (ire >= 97)              lut[y] = rgba4444(15, 1, 1, 15);  // Red: 100% clip (Y>=228)
            else                             lut[y] = rgba4444(g4, g4, g4, 15);// Neutral grayscale
        }
    }
}

// Minimal 5x7 uppercase bitmap font (digits 0-9, A-Z, '%', '+', '-', '/', ' ', '.')
static inline void glyph_5x7(char c, uint8_t rows[7]) {
    for (int i = 0; i < 7; ++i) rows[i] = 0;
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    switch (c) {
        case '0': { const uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '1': { const uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '2': { const uint8_t g[7]={0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '3': { const uint8_t g[7]={0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '4': { const uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '5': { const uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '6': { const uint8_t g[7]={0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '7': { const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '8': { const uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '9': { const uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'A': { const uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'B': { const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'C': { const uint8_t g[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'D': { const uint8_t g[7]={0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'E': { const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'F': { const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'G': { const uint8_t g[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'H': { const uint8_t g[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'I': { const uint8_t g[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'J': { const uint8_t g[7]={0x07,0x02,0x02,0x02,0x02,0x12,0x0C}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'K': { const uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'L': { const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'M': { const uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'N': { const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'O': { const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'P': { const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'Q': { const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'R': { const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'S': { const uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'T': { const uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'U': { const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'V': { const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'W': { const uint8_t g[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'X': { const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'Y': { const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case 'Z': { const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '%': { const uint8_t g[7]={0x19,0x19,0x02,0x04,0x08,0x13,0x13}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '+': { const uint8_t g[7]={0x00,0x04,0x04,0x1F,0x04,0x04,0x00}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '-': { const uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '/': { const uint8_t g[7]={0x01,0x02,0x02,0x04,0x08,0x08,0x10}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '.': { const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case ':': { const uint8_t g[7]={0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '(': { const uint8_t g[7]={0x02,0x04,0x08,0x08,0x08,0x04,0x02}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case ')': { const uint8_t g[7]={0x08,0x04,0x02,0x02,0x02,0x04,0x08}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '[': { const uint8_t g[7]={0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case ']': { const uint8_t g[7]={0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '_': { const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x00,0x1F}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '|': { const uint8_t g[7]={0x04,0x04,0x04,0x04,0x04,0x04,0x04}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '>': { const uint8_t g[7]={0x10,0x18,0x1C,0x1E,0x1C,0x18,0x10}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        case '<': { const uint8_t g[7]={0x01,0x03,0x07,0x0F,0x07,0x03,0x01}; for(int i=0;i<7;++i) rows[i]=g[i]; break; }
        default: break;
    }
}

static inline void draw_text(uint16_t *fb, int x, int y, const char *s, uint16_t col, int scale = 1) {
    if (!fb || !s) return;
    int cx = x;
    while (*s) {
        uint8_t rows[7];
        glyph_5x7(*s, rows);
        for (int r = 0; r < 7; ++r) {
            for (int c = 0; c < 5; ++c) {
                if ((rows[r] >> (4 - c)) & 1) {
                    for (int sy = 0; sy < scale; ++sy) {
                        int py = y + r * scale + sy;
                        if (py < 0 || py >= 480) continue;
                        for (int sx = 0; sx < scale; ++sx) {
                            int px = cx + c * scale + sx;
                            if (px >= 0 && px < 640) fb[py * 640 + px] = col;
                        }
                    }
                }
            }
        }
        cx += 6 * scale;
        ++s;
    }
}

static inline void fill_rect(uint16_t *fb, int x0, int y0, int w, int h, uint16_t col) {
    int x1 = x0 + w, y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > 640) x1 = 640;
    if (y1 > 480) y1 = 480;
    for (int y = y0; y < y1; ++y) {
        uint16_t *row = fb + y * 640;
        for (int x = x0; x < x1; ++x) row[x] = col;
    }
}

static inline void draw_border(uint16_t *fb, int x0, int y0, int w, int h, uint16_t col) {
    fill_rect(fb, x0, y0, w, 1, col);
    fill_rect(fb, x0, y0 + h - 1, w, 1, col);
    fill_rect(fb, x0, y0, 1, h, col);
    fill_rect(fb, x0 + w - 1, y0, 1, h, col);
}

// Detect whether Sony MENU / Fn / BIG6 covers the central shooting area.
// Checks 25x19 coarse grid across (120..520, 90..390) on Sony's clean HUD frame.
static inline int is_menu_covering_screen(const uint16_t *sony_hud) {
    if (!sony_hud) return 0;
    int opaque = 0;
    int total = 0;
    for (int y = 96; y <= 384; y += 16) {
        const uint16_t *row = sony_hud + y * 640;
        for (int x = 128; x <= 512; x += 16) {
            ++total;
            if ((row[x] & 0x000FU) >= 8U) ++opaque;
        }
    }
    return (opaque * 4 >= total); // >= 25% center coverage -> MENU/Fn/BIG6 active
}

// Composite overlay cleanly UNDER Sony's HUD (only writes where Sony HUD alpha == 0).
static inline void composite_under_hud(uint16_t *dst, const uint16_t *sony_hud, const uint16_t *overlay) {
    for (int i = 0; i < 640 * 480; ++i) {
        uint16_t h = sony_hud[i];
        uint16_t o = overlay[i];
        if ((h & 0x000FU) == 0U && (o & 0x000FU) != 0U) {
            dst[i] = o;
        } else {
            dst[i] = h;
        }
    }
}

struct RenderConfig {
    uint32_t mode;       // AssistMode (1=FC, 2=WFM, 3=Both)
    int      slog3;      // 1 = S-Log3 / Cine EI IRE scale, 0 = Rec.709 scale
    int      open_gate;  // 1 = 3:2 active rect (0,26,640,428), 0 = 16:9 rect (0,60,640,360)
    const char *toast;   // Optional temporary mode banner text (nullptr if none)
    const char *sraw_hud = 0;   // Optional 12-bit SRAW standby / recording status badge
    int      sraw_rec_active = 0; // 1 = Cinema Red REC tally pill + top tally brackets
    int      sraw_blink_on   = 1; // 1 Hz pulsing tally lamp state during recording
    int      preserve_bg     = 0; // 1 = Keep existing RGB pixels in overlay when drawing Waveform
    int      prev_y0;    // Input: previous dirty y0 in this overlay buffer (0..480, or 0 for full clear)
    int      prev_y1;    // Input: previous dirty y1 in this overlay buffer (0..480, or 480 for full clear)
    int      out_y0;     // Output: first modified scanline (inclusive)
    int      out_y1;     // Output: last modified scanline (exclusive)
};

// Render False Color, Luma Waveform, IRE Legend, and Spot IRE meter into a 640x480 RGBA4444 overlay buffer.
// y_plane: uncompressed 8-bit luma frame (width src_w, height src_h, line stride src_stride).
// hist_buf: caller-provided scratch array of size 256 * 100 uint16_t (51.2 KB) to avoid stack overflow.
static inline void render_assist_overlay(
    uint16_t *overlay,
    uint16_t *hist_buf,
    const uint8_t *y_plane,
    int src_w,
    int src_h,
    int src_stride,
    RenderConfig &cfg)
{
    int vid_y0 = cfg.open_gate ? 26 : 60;
    int vid_h  = cfg.open_gate ? 428 : 360;
    int has_fc = (cfg.mode == ASSIST_FALSE_COLOR || cfg.mode == ASSIST_BOTH) &&
                 y_plane && src_w > 0 && src_h > 0 && src_stride >= src_w;
    if (!has_fc && !cfg.preserve_bg) {
        int cy0 = (cfg.prev_y0 >= 0 && cfg.prev_y0 <= 480) ? cfg.prev_y0 : 0;
        int cy1 = (cfg.prev_y1 >= 0 && cfg.prev_y1 <= 480) ? cfg.prev_y1 : 480;
        if (cy0 < cy1) {
            uint64_t *ov64 = reinterpret_cast<uint64_t *>(overlay + cy0 * 640);
            int n64 = ((cy1 - cy0) * 640) / 4;
            for (int i = 0; i < n64; ++i) ov64[i] = 0ULL;
        }
    }

    int dirty_y0 = 480;
    int dirty_y1 = 0;
    auto mark_y = [&](int y0, int y1) {
        if (y0 < 0) y0 = 0;
        if (y1 > 480) y1 = 480;
        if (y0 < dirty_y0) dirty_y0 = y0;
        if (y1 > dirty_y1) dirty_y1 = y1;
    };

    auto draw_banners = [&]() {
        int next_ty = vid_y0 + 7;
        if (cfg.sraw_hud && cfg.sraw_hud[0]) {
            int len = 0; while (cfg.sraw_hud[len]) ++len;
            int dot_pad = cfg.sraw_rec_active ? 12 : 8;
            int tw = len * 6 + 16 + dot_pad;
            int tx = (640 - tw) / 2;
            uint16_t bg  = cfg.sraw_rec_active ? rgba4444(10, 0, 0, 14) : rgba4444(0, 0, 0, 13);
            uint16_t brd = cfg.sraw_rec_active ? rgba4444(15, 3, 3, 15) : rgba4444(14, 11, 2, 15);
            fill_rect(overlay, tx, next_ty, tw, 16, bg);
            draw_border(overlay, tx, next_ty, tw, 16, brd);
            if (cfg.sraw_rec_active) {
                uint16_t lamp = cfg.sraw_blink_on ? rgba4444(15, 2, 2, 15) : rgba4444(7, 1, 1, 15);
                fill_rect(overlay, tx + 6, next_ty + 4, 8, 8, lamp);
                // Cinema Line 3px red top tally bar + corner brackets (all inside top 24 scanlines -> <0.1ms flush!)
                uint16_t tally = rgba4444(15, 1, 1, 15);
                fill_rect(overlay, 0, vid_y0, 640, 3, tally);
                fill_rect(overlay, 0, vid_y0 + 3, 4, 16, tally);
                fill_rect(overlay, 636, vid_y0 + 3, 4, 16, tally);
                mark_y(vid_y0, vid_y0 + 19);
            } else {
                // Amber standby indicator dot
                fill_rect(overlay, tx + 6, next_ty + 5, 6, 6, rgba4444(15, 11, 1, 15));
            }
            draw_text(overlay, tx + 8 + dot_pad, next_ty + 4, cfg.sraw_hud, rgba4444(15, 15, 15, 15), 1);
            mark_y(next_ty, next_ty + 16);
            next_ty += 19;
        }
        if (cfg.toast && cfg.toast[0]) {
            int len = 0; while (cfg.toast[len]) ++len;
            int tw = len * 6 + 16;
            int tx = (640 - tw) / 2;
            fill_rect(overlay, tx, next_ty, tw, 17, rgba4444(0, 0, 0, 13));
            draw_border(overlay, tx, next_ty, tw, 17, rgba4444(15, 12, 2, 15));
            draw_text(overlay, tx + 8, next_ty + 5, cfg.toast, rgba4444(15, 15, 15, 15), 1);
            mark_y(next_ty, next_ty + 17);
        }
    };

    if (cfg.mode == ASSIST_OFF || !y_plane || src_w <= 0 || src_h <= 0 || src_stride < src_w) {
        draw_banners();
        cfg.out_y0 = dirty_y0;
        cfg.out_y1 = dirty_y1;
        return;
    }

    // Compute center spot average luma (~16x16 screen region)
    int spot_sum = 0, spot_cnt = 0;
    int ry_half = (src_h <= 200) ? 4 : 8;
    int cy0 = src_h / 2 - ry_half, cy1 = src_h / 2 + ry_half;
    int cx0 = src_w / 2 - 8, cx1 = src_w / 2 + 8;
    if (cy0 < 0) cy0 = 0; if (cy1 > src_h) cy1 = src_h;
    if (cx0 < 0) cx0 = 0; if (cx1 > src_w) cx1 = src_w;
    for (int sy = cy0; sy < cy1; ++sy) {
        const uint8_t *srow = y_plane + sy * src_stride;
        for (int sx = cx0; sx < cx1; ++sx) {
            spot_sum += srow[sx];
            ++spot_cnt;
        }
    }
    int spot_y   = spot_cnt > 0 ? (spot_sum / spot_cnt) : 0;
    int spot_ire = y8_to_ire((uint8_t)spot_y, cfg.slog3);

    // 1. False Color full-video overlay (64-bit packed stores + duplicate scanline copy)
    if (has_fc) {
        uint16_t lut[256];
        build_false_color_lut(lut, cfg.slog3);
        uint32_t y_step16 = ((uint32_t)src_h << 16) / (uint32_t)vid_h;
        uint32_t y_acc = 0;
        int prev_sy = -1;
        if (src_w == 640) {
            for (int dy = 0; dy < vid_h; ++dy) {
                int sy = (int)(y_acc >> 16);
                if (sy >= src_h) sy = src_h - 1;
                y_acc += y_step16;
                uint64_t *drow64 = reinterpret_cast<uint64_t *>(overlay + (vid_y0 + dy) * 640);
                if (sy == prev_sy && dy > 0) {
                    const uint64_t *prow64 = reinterpret_cast<const uint64_t *>(overlay + (vid_y0 + dy - 1) * 640);
                    for (int q = 0; q < 160; ++q) drow64[q] = prow64[q];
                    continue;
                }
                prev_sy = sy;
                const uint8_t *srow = y_plane + sy * src_stride;
                for (int q = 0; q < 160; ++q) {
                    int dx = q << 2;
                    uint64_t w = (uint64_t)lut[srow[dx + 0]] |
                                 ((uint64_t)lut[srow[dx + 1]] << 16) |
                                 ((uint64_t)lut[srow[dx + 2]] << 32) |
                                 ((uint64_t)lut[srow[dx + 3]] << 48);
                    drow64[q] = w;
                }
            }
        } else {
            uint32_t x_step16 = ((uint32_t)src_w << 16) / 640U;
            for (int dy = 0; dy < vid_h; ++dy) {
                int sy = (int)(y_acc >> 16);
                if (sy >= src_h) sy = src_h - 1;
                y_acc += y_step16;
                uint64_t *drow64 = reinterpret_cast<uint64_t *>(overlay + (vid_y0 + dy) * 640);
                if (sy == prev_sy && dy > 0) {
                    const uint64_t *prow64 = reinterpret_cast<const uint64_t *>(overlay + (vid_y0 + dy - 1) * 640);
                    for (int q = 0; q < 160; ++q) drow64[q] = prow64[q];
                    continue;
                }
                prev_sy = sy;
                const uint8_t *srow = y_plane + sy * src_stride;
                uint16_t *drow = overlay + (vid_y0 + dy) * 640;
                uint32_t x_acc = 0;
                for (int dx = 0; dx < 640; ++dx) {
                    drow[dx] = lut[srow[x_acc >> 16]];
                    x_acc += x_step16;
                }
            }
        }
        mark_y(vid_y0, vid_y0 + vid_h);

        // Compact ARRI IRE legend bar (bottom-left above Sony info strip)
        int lx = 14, ly = vid_y0 + vid_h - 24;
        fill_rect(overlay, lx - 3, ly - 3, 212, 20, rgba4444(0, 0, 0, 12));
        draw_border(overlay, lx - 3, ly - 3, 212, 20, rgba4444(8, 8, 8, 15));
        struct Swatch { uint16_t col; const char *lbl; };
        const Swatch sw_slog3[6] = {
            { rgba4444(6, 0, 12, 15),  "0"  },
            { rgba4444(1, 4, 15, 15),  "8"  },
            { rgba4444(2, 13, 3, 15),  "41" },
            { rgba4444(15, 7, 10, 15), "52" },
            { rgba4444(15, 14, 1, 15), "90" },
            { rgba4444(15, 1, 1, 15),  "94" },
        };
        const Swatch sw_709[6] = {
            { rgba4444(6, 0, 12, 15),  "0"  },
            { rgba4444(1, 4, 15, 15),  "5"  },
            { rgba4444(2, 13, 3, 15),  "45" },
            { rgba4444(15, 7, 10, 15), "58" },
            { rgba4444(15, 14, 1, 15), "94" },
            { rgba4444(15, 1, 1, 15),  "100" },
        };
        const Swatch *sw = cfg.slog3 ? sw_slog3 : sw_709;
        for (int i = 0; i < 6; ++i) {
            int sx = lx + i * 34;
            fill_rect(overlay, sx, ly + 2, 10, 10, sw[i].col);
            draw_text(overlay, sx + 13, ly + 3, sw[i].lbl, rgba4444(15, 15, 15, 15), 1);
        }
    }

    // 2. Luma Waveform scope (256x100 trace inside 292x120 panel, bottom-right)
    if ((cfg.mode == ASSIST_WAVEFORM || cfg.mode == ASSIST_BOTH) && hist_buf) {
        const int W = 256;
        const int H = 100;
        uint64_t *h64 = reinterpret_cast<uint64_t *>(hist_buf);
        for (int i = 0; i < (W * H) / 4; ++i) h64[i] = 0ULL;

        // Precompute y -> histogram row LUT using exact mode IRE curve (Rec.709 0..235 vs S-Log3 0..255)
        uint8_t y_to_row[256];
        for (int y = 0; y < 256; ++y) {
            int ire = y8_to_ire((uint8_t)y, cfg.slog3);
            if (ire < 0) ire = 0;
            if (ire > 100) ire = 100;
            y_to_row[y] = (uint8_t)((H - 1) - (ire * (H - 1)) / 100);
        }

        // Dense sampling: every horizontal column (x_step=1, all 640 cols) and every 2nd row (180 rows)
        // so thin specular highlights and small light sources are never dropped.
        int y_step = (src_h >= 360) ? 2 : 1;
        int w_lim = (src_w <= 640) ? src_w : 640;
        uint8_t x_to_col[640];
        uint32_t col_step16 = ((uint32_t)W << 16) / (uint32_t)w_lim;
        uint32_t col_acc = 0;
        for (int sx = 0; sx < w_lim; ++sx) {
            int col = (int)(col_acc >> 16);
            if (col >= W) col = W - 1;
            x_to_col[sx] = (uint8_t)col;
            col_acc += col_step16;
        }
        for (int sy = 0; sy < src_h; sy += y_step) {
            const uint8_t *srow = y_plane + sy * src_stride;
            for (int sx = 0; sx < w_lim; ++sx) {
                int row = (int)y_to_row[srow[sx]];
                uint16_t &cell = hist_buf[(row << 8) + x_to_col[sx]];
                if (cell < 65535U) ++cell;
            }
        }

        int px = 336;
        int py = vid_y0 + vid_h - 126;
        int pw = 292; // 28px IRE label gutter + 256px trace + 8px right margin
        int ph = 120; // 14px header + 100px trace + 6px bottom margin
        int gx = px + 28;
        int gy = py + 14;

        // Translucent dark scope panel + border
        fill_rect(overlay, px, py, pw, ph, rgba4444(0, 0, 0, 12));
        draw_border(overlay, px, py, pw, ph, rgba4444(9, 9, 9, 15));
        mark_y(py, py + ph);

        // Header: "WFM SLOG3  SPOT 41%" or "WFM 709    SPOT 56%"
        char hdr[32];
        int p = 0;
        const char *tag = cfg.slog3 ? "WFM SLOG3  SPOT " : "WFM 709    SPOT ";
        while (tag[p]) { hdr[p] = tag[p]; ++p; }
        if (spot_ire >= 100) hdr[p++] = (char)('0' + (spot_ire / 100));
        if (spot_ire >= 10)  hdr[p++] = (char)('0' + ((spot_ire / 10) % 10));
        hdr[p++] = (char)('0' + (spot_ire % 10));
        hdr[p++] = '%';
        hdr[p] = 0;
        draw_text(overlay, px + 6, py + 4, hdr, rgba4444(14, 15, 14, 15), 1);

        // Dotted IRE graticule lines + labels
        const int grats_slog3[5] = { 94, 70, 52, 41, 0 };
        const int grats_709[5]   = { 100, 70, 58, 45, 0 };
        const char *glbl_s3[5]   = { "94", "70", "52", "41", " 0" };
        const char *glbl_709[5]  = { "100", "70", "58", "45", " 0" };
        const int *grats = cfg.slog3 ? grats_slog3 : grats_709;
        const char *const *glbls = cfg.slog3 ? glbl_s3 : glbl_709;
        int clip_ire = cfg.slog3 ? 93 : 97;

        for (int g = 0; g < 5; ++g) {
            int ry = gy + (H - 1) - (grats[g] * (H - 1)) / 100;
            uint16_t lcol = (g == 0) ? rgba4444(12, 3, 3, 15) :
                            (g == 3) ? rgba4444(3, 10, 4, 15) :
                            (g == 2) ? rgba4444(11, 5, 7, 15) :
                                       rgba4444(6, 6, 6, 15);
            for (int dx = 0; dx < W; dx += 4) {
                overlay[ry * 640 + gx + dx] = lcol;
            }
            int ly = ry - 3;
            if (ly < gy) ly = gy;
            if (ly > gy + H - 7) ly = gy + H - 7;
            draw_text(overlay, px + 4, ly, glbls[g], lcol, 1);
        }

        // Render crisp phosphor waveform trace (calibrated for 3x denser 640-column sampling)
        for (int r = 0; r < H; ++r) {
            int ire_row = ((H - 1 - r) * 100) / (H - 1);
            uint16_t *drow = overlay + (gy + r) * 640 + gx;
            const uint16_t *hrow = hist_buf + (r << 8);
            for (int c = 0; c < W; ++c) {
                uint16_t cnt = hrow[c];
                if (!cnt) continue;
                if (ire_row >= clip_ire) {
                    drow[c] = rgba4444(15, 2, 2, 15); // Clip warning red
                } else if (cnt >= 16) {
                    drow[c] = rgba4444(13, 15, 13, 15); // Bright white-green hot trace
                } else if (cnt >= 6) {
                    drow[c] = rgba4444(5, 15, 7, 15);   // Vivid green trace
                } else if (cnt >= 2) {
                    drow[c] = rgba4444(3, 13, 5, 15);   // Medium phosphor
                } else {
                    drow[c] = rgba4444(2, 10, 4, 15);   // Clearly visible single-hit highlight trace
                }
            }
        }

        // Subtle center spot crosshair (11x11 open center)
        int mx = 320, my = vid_y0 + vid_h / 2;
        uint16_t ccol = rgba4444(15, 15, 15, 15);
        fill_rect(overlay, mx - 7, my, 4, 1, ccol);
        fill_rect(overlay, mx + 4, my, 4, 1, ccol);
        fill_rect(overlay, mx, my - 7, 1, 4, ccol);
        fill_rect(overlay, mx, my + 4, 1, 4, ccol);
        mark_y(my - 7, my + 8);
    }

    // 3. Optional SRAW 12-bit HUD & mode toast banner (top-center below Sony top bar)
    draw_banners();

    cfg.out_y0 = dirty_y0;
    cfg.out_y1 = dirty_y1;
}

} // namespace exposure_assist

#endif
