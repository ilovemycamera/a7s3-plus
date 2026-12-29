/*
 * sraw_tool — SRAW v3 12-bit RDC6 / RAW16 Test Clip Generator, Inspector,
 *             PPM Frame Exporter, and Premiere Pro SRAWImporter.bundle ABI Verifier.
 */

#include "PrSDKImport.h"
#include "PrSDKPPixCreatorSuite.h"
#include "PrSDKPPixCacheSuite.h"
#include "PrSDKPPixSuite.h"
#include "PrSDKTimeSuite.h"
#include "SPBasic.h"

#include "sraw_codec.h"
#include "sraw_metal_ui.h"
#include "sraw_source_cmd.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

// ---------- Synthetic 12-bit RDC6 SRAW v3 + Synced Stereo 48 kHz WAV Generator ----------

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

static bool write_test_wav(const std::string &wav_path, uint32_t sample_rate, uint32_t num_frames) {
    int fd = ::open(wav_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;

    uint32_t data_bytes = num_frames * 4U; // 16-bit stereo
    uint8_t hdr[44] = {0};
    std::memcpy(hdr + 0, "RIFF", 4);
    sraw::wr_u32(hdr + 4, 36U + data_bytes);
    std::memcpy(hdr + 8, "WAVE", 4);
    std::memcpy(hdr + 12, "fmt ", 4);
    sraw::wr_u32(hdr + 16, 16U);
    sraw::wr_u16(hdr + 20, 1U);     // PCM
    sraw::wr_u16(hdr + 22, 2U);     // 2 channels
    sraw::wr_u32(hdr + 24, sample_rate);
    sraw::wr_u32(hdr + 28, sample_rate * 4U);
    sraw::wr_u16(hdr + 32, 4U);
    sraw::wr_u16(hdr + 34, 16U);
    std::memcpy(hdr + 36, "data", 4);
    sraw::wr_u32(hdr + 40, data_bytes);

    std::vector<int16_t> pcm(static_cast<size_t>(num_frames) * 2U);
    for (uint32_t i = 0; i < num_frames; ++i) {
        double t = static_cast<double>(i) / static_cast<double>(sample_rate);
        pcm[i * 2 + 0] = static_cast<int16_t>(std::sin(2.0 * M_PI * 440.0 * t) * 12000.0);
        pcm[i * 2 + 1] = static_cast<int16_t>(std::sin(2.0 * M_PI * 880.0 * t) * 10000.0);
    }
    bool ok = write_exact(fd, hdr, sizeof(hdr)) && write_exact(fd, pcm.data(), data_bytes);
    ::close(fd);
    return ok;
}

static bool generate_test_sraw(
    const std::string &sraw_path,
    uint32_t width,
    uint32_t height,
    uint32_t num_frames,
    bool write_index = true,
    uint32_t raw_fmt = 6U,
    bool embed_aud3_only = false,
    bool embed_gyro = false)
{
    std::string wav_name = "TEST_CLIP.WAV";
    std::string dir;
    auto slash = sraw_path.find_last_of("/\\");
    if (slash != std::string::npos) {
        dir = sraw_path.substr(0, slash + 1);
        std::string stem = sraw_path.substr(slash + 1);
        auto dot = stem.find_last_of('.');
        if (dot != std::string::npos) stem = stem.substr(0, dot);
        wav_name = stem + ".WAV";
    }

    uint32_t fps_num = 24000U, fps_den = 1001U, sr = 48000U;
    uint32_t wav_samples = static_cast<uint32_t>((static_cast<uint64_t>(num_frames) * sr * fps_den + fps_num / 2) / fps_num);
    if (embed_aud3_only) {
        ::unlink((dir + wav_name).c_str());
        wav_name.clear();
    } else if (!write_test_wav(dir + wav_name, sr, wav_samples)) {
        return false;
    }

    int fd = ::open(sraw_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;

    uint32_t active_w = width;
    uint32_t active_h = height;
    uint32_t mode_key = 0x0820U;
    if (width == 4288U && height == 2848U) {
        active_w = 4240U;
        active_h = 2832U;
        mode_key = 0x0821U; // IMX510 12 MP 3:2 Open Gate active optical window
    } else if (width == 4288U && height == 2408U) {
        active_w = 4240U;
        active_h = 2392U;
    }

    uint64_t out_frame_bytes = (raw_fmt == 4U)
        ? (static_cast<uint64_t>(width / 64U) * (height / 2U) * 60ULL)
        : (raw_fmt == 5U)
            ? (static_cast<uint64_t>(width / 64U) * (height / 2U) * 64ULL)
            : (raw_fmt == 7U)
                ? (static_cast<uint64_t>(width / 64U) * (height / 2U) * 30ULL)
                : (static_cast<uint64_t>(width) * height);

    // 4096-byte SRAW v3 File Header
    std::vector<uint8_t> hdr(4096, 0);
    std::memcpy(hdr.data() + 0, "A7S3SRAW", 8);
    sraw::wr_u32(hdr.data() + 8,  3U);             // version = 3
    sraw::wr_u32(hdr.data() + 12, mode_key);
    sraw::wr_u32(hdr.data() + 16, width);
    sraw::wr_u32(hdr.data() + 20, height);
    sraw::wr_u32(hdr.data() + 24, active_w);
    sraw::wr_u32(hdr.data() + 28, active_h);
    sraw::wr_u64(hdr.data() + 32, out_frame_bytes);
    sraw::wr_u64(hdr.data() + 40, num_frames);
    sraw::wr_u32(hdr.data() + 48, raw_fmt);        // 4 = RDC4 SRAW-LT, 6 = RDC6 SRAW-HQ
    sraw::wr_u32(hdr.data() + 52, fps_num);
    sraw::wr_u32(hdr.data() + 56, fps_den);
    sraw::wr_u32(hdr.data() + 60, 41708U);
    sraw::wr_u32(hdr.data() + 64, 4096U);
    sraw::wr_u32(hdr.data() + 68, 64U);
    sraw::wr_u32(hdr.data() + 72, 0U);             // RGGB
    sraw::wr_u32(hdr.data() + 76, 512U);           // black_level
    sraw::wr_u32(hdr.data() + 80, 65535U);         // white_level
    sraw::wr_u32(hdr.data() + 84, 12U);            // 12-bit
    sraw::wr_u32(hdr.data() + 88, embed_gyro ? (2U | 4U) : 2U); // S-Log3 flag when embed_gyro
    sraw::wr_u32(hdr.data() + 100, 0x01020304U);   // 01:02:03:04 BCD TC
    sraw::wr_u32(hdr.data() + 112, sr);
    sraw::wr_u16(hdr.data() + 116, 2U);
    sraw::wr_u16(hdr.data() + 118, 16U);
    sraw::wr_u32(hdr.data() + 124, 5500U);         // 5500K WB
    std::memcpy(hdr.data() + 128, "SONY", 5);
    std::memcpy(hdr.data() + 144, "ILCE-7SM3", 10);
    std::snprintf(reinterpret_cast<char *>(hdr.data() + 176), 32, "A001");
    std::snprintf(reinterpret_cast<char *>(hdr.data() + 208), 32, "%s", wav_name.c_str());
    std::snprintf(reinterpret_cast<char *>(hdr.data() + 240), 24, "2026-12-27 03:00:00");
    sraw::wr_u32(hdr.data() + 340, 800U);          // ISO 800
    sraw::wr_u32(hdr.data() + 344, 1U);            // 1/48s
    sraw::wr_u32(hdr.data() + 348, 48U);
    sraw::wr_u32(hdr.data() + 352, embed_gyro ? 3U : 0U);
    sraw::wr_u32(hdr.data() + 356, 180000U);       // 180.0 deg shutter angle
    if (embed_gyro) {
        uint8_t *ext = hdr.data() + 512U;
        std::memcpy(ext + 0U, "SRAWEXT1", 8U);
        sraw::wr_u32(ext + 8U,  1U);
        sraw::wr_u32(ext + 12U, 180U);  // f/1.80
        sraw::wr_u32(ext + 16U, 2000U); // 20.00 mm
        sraw::wr_u32(ext + 20U, 2000U); // 20.00 mm 35mm equiv
        sraw::wr_u32(ext + 24U, 850U);  // 0.85 m focus distance
        sraw::wr_u32(ext + 28U, 800U);  // Base ISO 800
        sraw::wr_u32(ext + 32U, 400U);  // Cine EI 400 EI (-1 EV monitoring offset)
        ext[40U] = 1U;                  // Daylight WB
        ext[41U] = 1U;                  // Manual AE
        ext[42U] = 2U;                  // IBIS Active
        sraw::wr_u16(ext + 44U, 4465U);
        sraw::wr_u16(ext + 46U, 4096U);
        sraw::wr_u16(ext + 48U, 3413U);
        std::snprintf(reinterpret_cast<char *>(ext + 52U),  64U, "FE 20mm F1.8 G");
        std::snprintf(reinterpret_cast<char *>(ext + 116U), 32U, "s-log3-cine");
        std::snprintf(reinterpret_cast<char *>(ext + 148U), 32U, "s-gamut3-cine");
    }

    if (!write_exact(fd, hdr.data(), hdr.size())) {
        ::close(fd);
        return false;
    }

    float rg, gg, bg;
    sraw::compute_wb_gains(5500U, rg, gg, bg);

    std::vector<uint16_t> bayer(static_cast<size_t>(width) * height);
    std::vector<uint8_t> rdc_payload(static_cast<size_t>(width) * height);
    std::vector<sraw::FrameEntry> entries;
    struct AudIdxRec { uint64_t off; uint32_t bytes; };
    std::vector<AudIdxRec> aud_entries;
    uint64_t cur_off = 4096ULL;
    uint32_t aud_cursor_samples = 0U;

    for (uint32_t f = 0; f < num_frames; ++f) {
        if (embed_aud3_only) {
            uint32_t next_samp = static_cast<uint32_t>((static_cast<uint64_t>(f + 1U) * wav_samples) / std::max(1U, num_frames));
            uint32_t chunk_samp = (next_samp > aud_cursor_samples) ? (next_samp - aud_cursor_samples) : 0U;
            if (chunk_samp > 0U) {
                uint32_t pcm_bytes = chunk_samp * 4U;
                uint32_t pad_bytes = (16U - (pcm_bytes & 15U)) & 15U;
                std::vector<int16_t> pcm(static_cast<size_t>(chunk_samp) * 2U);
                for (uint32_t s = 0; s < chunk_samp; ++s) {
                    double t = static_cast<double>(aud_cursor_samples + s) / static_cast<double>(sr);
                    pcm[s * 2 + 0] = static_cast<int16_t>(std::sin(2.0 * M_PI * 440.0 * t) * 14000.0);
                    pcm[s * 2 + 1] = static_cast<int16_t>(std::sin(2.0 * M_PI * 880.0 * t) * 11000.0);
                }
                uint8_t ahdr[64] = {0};
                sraw::wr_u32(ahdr + 0, sraw::kChunkMagicAUD3);
                sraw::wr_u32(ahdr + 4, static_cast<uint32_t>(aud_entries.size()));
                sraw::wr_u32(ahdr + 8, pcm_bytes);
                sraw::wr_u16(ahdr + 12, static_cast<uint16_t>(pad_bytes));
                sraw::wr_u64(ahdr + 24, aud_cursor_samples);
                uint8_t zpad[16] = {0};
                if (!write_exact(fd, ahdr, sizeof(ahdr)) ||
                    !write_exact(fd, pcm.data(), pcm_bytes) ||
                    (pad_bytes > 0U && !write_exact(fd, zpad, pad_bytes))) {
                    ::close(fd);
                    return false;
                }
                aud_entries.push_back({cur_off + 64ULL, pcm_bytes});
                cur_off += 64ULL + pcm_bytes + pad_bytes;
                aud_cursor_samples = next_samp;
            }
        }
        // Synthesize animated 12-bit linear Macbeth/Cinema Color Chart + moving highlight bar in RGGB Bayer
        float bar_x = static_cast<float>((f * active_w) / std::max(1U, num_frames));
        for (uint32_t y = 0; y < height; ++y) {
            if (y >= active_h) {
                for (uint32_t x = 0; x < width; ++x) {
                    bayer[static_cast<size_t>(y) * width + x] = 512U;
                }
                continue;
            }
            float fy = static_cast<float>(y) / static_cast<float>(active_h);
            for (uint32_t x = 0; x < width; ++x) {
                if (x >= active_w) {
                    bayer[static_cast<size_t>(y) * width + x] = 512U;
                    continue;
                }
                float fx = static_cast<float>(x) / static_cast<float>(active_w);
                float r_scene = 0.18f, g_scene = 0.18f, b_scene = 0.18f;
                if (fy < 0.55f) {
                    int band = static_cast<int>(fx * 6.0f);
                    switch (band) {
                        case 0: r_scene = 0.75f; g_scene = 0.75f; b_scene = 0.75f; break; // White
                        case 1: r_scene = 0.75f; g_scene = 0.65f; b_scene = 0.08f; break; // Yellow
                        case 2: r_scene = 0.08f; g_scene = 0.68f; b_scene = 0.72f; break; // Cyan
                        case 3: r_scene = 0.10f; g_scene = 0.65f; b_scene = 0.12f; break; // Green
                        case 4: r_scene = 0.72f; g_scene = 0.12f; b_scene = 0.68f; break; // Magenta
                        default:r_scene = 0.78f; g_scene = 0.10f; b_scene = 0.10f; break; // Red
                    }
                } else {
                    // Continuous 14-stop exposure ramp + moving specular bar
                    float ramp = std::pow(fx, 2.2f) * 1.15f;
                    if (std::fabs(static_cast<float>(x) - bar_x) < (active_w * 0.02f)) {
                        ramp = 0.95f;
                    }
                    r_scene = g_scene = b_scene = ramp;
                }

                // Inverse WB to native raw sensor channels + black_level=512
                int phase = ((y & 1U) << 1) | (x & 1U);
                float raw_norm = (phase == 0) ? (r_scene / rg)
                               : (phase == 3) ? (b_scene / bg)
                                              : (g_scene / gg);
                int32_t dn = 512 + static_cast<int32_t>(std::lround(raw_norm * (65535.0f - 512.0f)));
                if (dn < 512) dn = 512;
                if (dn > 65535) dn = 65535;
                bayer[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(dn);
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
            gyro_pkt.resize(8U); // ~200 Hz IMU stream (8 samples per 23.976p frame)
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

        sraw::FrameEntry fe;
        fe.file_offset = cur_off;
        fe.payload_len = static_cast<uint32_t>(pay_sz);
        fe.gyro_bytes  = g_bytes;
        fe.gyro_slots  = static_cast<uint8_t>(gyro_pkt.size());
        fe.flags       = 1;
        entries.push_back(fe);
        cur_off += 64ULL + pay_sz + g_bytes;
    }

    if (write_index) {
        uint64_t index_off = cur_off;
        std::vector<uint8_t> idx_blob(entries.size() * 16U, 0);
        for (size_t i = 0; i < entries.size(); ++i) {
            uint8_t *ep = idx_blob.data() + i * 16U;
            sraw::wr_u64(ep + 0, entries[i].file_offset);
            sraw::wr_u32(ep + 8, entries[i].payload_len);
            sraw::wr_u16(ep + 12, entries[i].gyro_bytes);
            ep[14] = entries[i].gyro_slots;
            ep[15] = entries[i].flags;
        }
        uint64_t crc = sraw::fnv1a_64(idx_blob.data(), idx_blob.size());
        uint8_t ihdr[32] = {0};
        std::memcpy(ihdr + 0, "A7M4INDX", 8);
        sraw::wr_u32(ihdr + 8, 1U);
        sraw::wr_u32(ihdr + 12, static_cast<uint32_t>(entries.size()));
        sraw::wr_u32(ihdr + 16, 16U);
        sraw::wr_u32(ihdr + 20, 0U);
        sraw::wr_u64(ihdr + 24, crc);

        if (!write_exact(fd, ihdr, sizeof(ihdr)) ||
            !write_exact(fd, idx_blob.data(), idx_blob.size())) {
            ::close(fd);
            return false;
        }
        cur_off += sizeof(ihdr) + idx_blob.size();

        uint64_t aud_index_off = 0ULL;
        uint64_t aud_total_bytes = static_cast<uint64_t>(aud_cursor_samples) * 4ULL;
        if (!aud_entries.empty()) {
            aud_index_off = cur_off;
            std::vector<uint8_t> ablob(aud_entries.size() * 16U, 0);
            for (size_t i = 0; i < aud_entries.size(); ++i) {
                uint8_t *ep = ablob.data() + i * 16U;
                sraw::wr_u64(ep + 0, aud_entries[i].off);
                sraw::wr_u32(ep + 8, aud_entries[i].bytes);
                sraw::wr_u32(ep + 12, static_cast<uint32_t>(i));
            }
            uint64_t acrc = sraw::fnv1a_64(ablob.data(), ablob.size());
            uint8_t ahdr[32] = {0};
            std::memcpy(ahdr + 0, "A7S3AUDX", 8);
            sraw::wr_u32(ahdr + 8, 1U);
            sraw::wr_u32(ahdr + 12, static_cast<uint32_t>(aud_entries.size()));
            sraw::wr_u32(ahdr + 16, 16U);
            sraw::wr_u32(ahdr + 20, 0U);
            sraw::wr_u64(ahdr + 24, acrc);
            if (!write_exact(fd, ahdr, sizeof(ahdr)) ||
                !write_exact(fd, ablob.data(), ablob.size())) {
                ::close(fd);
                return false;
            }
        }

        // Update average frame_bytes (+32) for VBR RDC7
        if (raw_fmt == 7U && !entries.empty()) {
            uint64_t sum_pay = 0ULL;
            for (const auto &e : entries) sum_pay += e.payload_len;
            uint8_t fb8[8] = {0};
            sraw::wr_u64(fb8, sum_pay / entries.size());
            (void)::pwrite(fd, fb8, sizeof(fb8), 32);
        }

        // Update index_off (+264), aud_index_off (+272), aud_total_pcm_bytes (+280) in file header
        uint8_t ioff_buf[24] = {0};
        sraw::wr_u64(ioff_buf + 0,  index_off);
        sraw::wr_u64(ioff_buf + 8,  aud_index_off);
        sraw::wr_u64(ioff_buf + 16, aud_total_bytes);
        if (::pwrite(fd, ioff_buf, sizeof(ioff_buf), 264) != static_cast<ssize_t>(sizeof(ioff_buf))) {
            ::close(fd);
            return false;
        }
    }

    ::close(fd);
    return true;
}

// ---------- Mock Premiere Pro 26.0 Host Suites to Test SRAWImporter.bundle Directly ----------

struct MockPPix {
    csSDK_int32   w;
    csSDK_int32   h;
    csSDK_int32   pos_stride;
    csSDK_int32   row_bytes;
    PrPixelFormat fmt;
    std::vector<uint8_t> data;
};

static bool g_mock_negative_row_bytes = false;

static prSuiteError mock_CreatePPix(
    PPixHand *outPPix,
    PrPPixBufferAccess /*access*/,
    PrPixelFormat pixelFormat,
    const prRect *bounds)
{
    if (!outPPix || !bounds) return suiteError_InvalidParms;
    auto *p = new MockPPix();
    p->w = bounds->right - bounds->left;
    p->h = bounds->bottom - bounds->top;
    p->fmt = pixelFormat;
    int bpp = (pixelFormat == PrPixelFormat_BGRA_4444_8u) ? 4 : 16;
    p->pos_stride = p->w * bpp;
    p->row_bytes  = g_mock_negative_row_bytes ? -p->pos_stride : p->pos_stride;
    p->data.resize(static_cast<size_t>(p->pos_stride) * p->h, 0);
    *outPPix = reinterpret_cast<PPixHand>(p);
    return suiteError_NoError;
}

static prSuiteError mock_DisposePPix(PPixHand ppix) {
    delete reinterpret_cast<MockPPix *>(ppix);
    return suiteError_NoError;
}

static prSuiteError mock_GetPixels(PPixHand ppix, PrPPixBufferAccess, char **outAddr) {
    auto *p = reinterpret_cast<MockPPix *>(ppix);
    if (!p || !outAddr) return suiteError_InvalidParms;
    if (p->row_bytes < 0 && p->h > 0) {
        *outAddr = reinterpret_cast<char *>(p->data.data() + static_cast<size_t>(p->h - 1) * p->pos_stride);
    } else {
        *outAddr = reinterpret_cast<char *>(p->data.data());
    }
    return suiteError_NoError;
}

static prSuiteError mock_GetRowBytes(PPixHand ppix, csSDK_int32 *outRB) {
    auto *p = reinterpret_cast<MockPPix *>(ppix);
    if (!p || !outRB) return suiteError_InvalidParms;
    *outRB = p->row_bytes;
    return suiteError_NoError;
}

static prSuiteError mock_GetFrameFromCache(
    csSDK_uint32, csSDK_int32, csSDK_int32, csSDK_int32,
    imFrameFormat *, PPixHand *outFrame, void *, csSDK_int32)
{
    if (outFrame) *outFrame = nullptr;
    return suiteError_Fail;
}

static prSuiteError mock_AddFrameToCache(
    csSDK_uint32, csSDK_int32, PPixHand, csSDK_int32, void *, csSDK_int32)
{
    return suiteError_NoError;
}

static prSuiteError mock_GetTicksPerSecond(PrTime *outTicks) {
    *outTicks = 254016000000LL;
    return suiteError_NoError;
}

static PrSDKPPixCreatorSuite g_mockCreator = {};
static PrSDKPPixCacheSuite   g_mockCache   = {};
static PrSDKPPixSuite        g_mockPPix    = {};
static PrSDKTimeSuite        g_mockTime    = {};

static SPErr SPAPI mock_AcquireSuite(const char *name, int /*ver*/, const void **outSuite) {
    if (std::strcmp(name, kPrSDKPPixCreatorSuite) == 0) { *outSuite = &g_mockCreator; return kSPNoError; }
    if (std::strcmp(name, kPrSDKPPixCacheSuite) == 0)   { *outSuite = &g_mockCache;   return kSPNoError; }
    if (std::strcmp(name, kPrSDKPPixSuite) == 0)        { *outSuite = &g_mockPPix;    return kSPNoError; }
    if (std::strcmp(name, kPrSDKTimeSuite) == 0)        { *outSuite = &g_mockTime;    return kSPNoError; }
    return kSPBadParameterError;
}
static SPErr SPAPI mock_ReleaseSuite(const char *, int) { return kSPNoError; }

static SPBasicSuite g_mockBasic = {};

static SPBasicSuite *mock_getSPBasicSuite() { return &g_mockBasic; }

static char **mock_newHandle(csSDK_uint32 sz) {
    char *mem = static_cast<char *>(std::calloc(1, sz));
    char **h = static_cast<char **>(std::malloc(sizeof(char *)));
    *h = mem;
    return h;
}
static void mock_disposeHandle(char **h) {
    if (h) {
        std::free(*h);
        std::free(h);
    }
}

static std::vector<prUTF16Char> make_utf16(const std::string &s) {
    std::vector<prUTF16Char> out(s.size() + 1, 0);
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<prUTF16Char>(static_cast<unsigned char>(s[i]));
    }
    return out;
}

static int run_plugin_abi_test(const std::string &exec_path, const std::string &sraw_path) {
    g_mockBasic.AcquireSuite      = mock_AcquireSuite;
    g_mockBasic.ReleaseSuite      = mock_ReleaseSuite;
    g_mockCreator.CreatePPix      = mock_CreatePPix;
    g_mockPPix.Dispose            = mock_DisposePPix;
    g_mockPPix.GetPixels          = mock_GetPixels;
    g_mockPPix.GetRowBytes        = mock_GetRowBytes;
    g_mockCache.GetFrameFromCache = mock_GetFrameFromCache;
    g_mockCache.AddFrameToCache   = mock_AddFrameToCache;
    g_mockTime.GetTicksPerSecond  = mock_GetTicksPerSecond;

    void *dl = ::dlopen(exec_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        std::fprintf(stderr, "dlopen failed: %s\n", ::dlerror());
        return 1;
    }
    auto entry = reinterpret_cast<ImportEntryFunc>(::dlsym(dl, "xImportEntry"));
    if (!entry) {
        std::fprintf(stderr, "xImportEntry symbol missing\n");
        ::dlclose(dl);
        return 1;
    }

    PlugMemoryFuncs memFuncs = {};
    memFuncs.newHandle     = mock_newHandle;
    memFuncs.disposeHandle = mock_disposeHandle;

    PlugUtilFuncs utilFuncs = {};
    utilFuncs.getSPBasicSuite = mock_getSPBasicSuite;

    piSuites suites = {};
    suites.memFuncs  = &memFuncs;
    suites.utilFuncs = &utilFuncs;

    imStdParms parms = {};
    parms.imInterfaceVer = IMPORTMOD_VERSION;
    parms.piSuites       = &suites;

    // 1. imInit, imGetSupports8, imGetSupportsPerInstancePrefs & imGetIndFormat
    imImportInfoRec initInfo = {};
    assert(entry(imInit, &parms, &initInfo, nullptr) == imIsCacheable);
    assert(initInfo.hasSourceSettingsEffect == kPrTrue || initInfo.hasSetup == kPrTrue);
    assert(entry(imGetSupports8, &parms, nullptr, nullptr) == malSupports8);
    assert(entry(imGetSupportsPerInstancePrefs, &parms, nullptr, nullptr) == malSupportsPerInstancePrefs);

    imIndFormatRec fmtRec = {};
    assert(entry(imGetIndFormat, &parms, reinterpret_cast<void *>(0), &fmtRec) == malNoError);
    assert(fmtRec.filetype == 'SRAW');
    assert(std::strcmp(fmtRec.PlatformExtension, "sraw") == 0);

    // 2. Reject non-.sraw MP4 paths immediately
    imFileRef badRef = imInvalidHandleValue;
    imFileOpenRec8 badOpen = {};
    auto badPathU16 = make_utf16("/tmp/not_a_sraw.mp4");
    badOpen.fileinfo.filepath = badPathU16.data();
    assert(entry(imOpenFile8, &parms, &badRef, &badOpen) == imBadFile);

    // 3. Open real .SRAW clip
    imFileRef fileRef = imInvalidHandleValue;
    imFileOpenRec8 openRec = {};
    auto srawPathU16 = make_utf16(sraw_path);
    openRec.fileinfo.filepath = srawPathU16.data();
    assert(entry(imOpenFile8, &parms, &fileRef, &openRec) == malNoError);
    assert(fileRef != imInvalidHandleValue);
    assert(openRec.privatedata != nullptr);

    // 4. imGetInfo8
    imFileInfoRec8 infoRec = {};
    infoRec.privatedata = openRec.privatedata;
    infoRec.vidInfo.importerID = 42;
    assert(entry(imGetInfo8, &parms, &openRec.fileinfo, &infoRec) == malNoError);
    assert(infoRec.hasVideo == kPrTrue);
    assert(infoRec.vidScale > 0 && infoRec.vidSampleSize > 0);
    assert(infoRec.sourceSettingsMatchName[0] == 'A');

    // 4a. Verify imPerformSourceSettingsCommand handshake for dockable Premiere Effect Controls Source tab
    sraw::SourceSettingsCommandPacket cmdPkt{};
    imSourceSettingsCommandRec ssCmdRec = {};
    ssCmdRec.ioData        = reinterpret_cast<char *>(&cmdPkt);
    ssCmdRec.inDataSize    = static_cast<csSDK_int32>(sizeof(cmdPkt));
    ssCmdRec.inPrivateData = infoRec.privatedata;
    assert(entry(imPerformSourceSettingsCommand, &parms, &openRec.fileinfo, &ssCmdRec) == malNoError);
    assert(cmdPkt.magic == sraw::kSourceCmdMagic && cmdPkt.clip_iso > 0U &&
           cmdPkt.clip_base_iso >= 400U && cmdPkt.clip_wb_kelvin >= 2000U);
    assert(sraw::ClipInfo::infer_dual_base_iso(3200U, false, 0U) == 640U);
    assert(sraw::ClipInfo::infer_dual_base_iso(12800U, false, 0U) == 12800U);
    assert(sraw::ClipInfo::infer_dual_base_iso(3200U, true, 1U) == 800U);
    assert(sraw::ClipInfo::infer_dual_base_iso(20000U, true, 1U) == 16000U);
    assert(sraw::ClipInfo::infer_dual_base_iso(12800U, true, 3U) == 12800U);

    // 4b. Verify firstTime silent imGetPrefs8 initialization + Exposure EV / S-Log3 Source Settings rendering!
    imGetPrefsRec prefsRec = {};
    assert(entry(imGetPrefs8, &parms, &openRec.fileinfo, &prefsRec) == malNoError);
    assert(prefsRec.prefsLength == static_cast<csSDK_int32>(sizeof(sraw::RawDecodeSettings)));
    sraw::RawDecodeSettings customPrefs{};
    prefsRec.prefs     = reinterpret_cast<char *>(&customPrefs);
    prefsRec.firstTime = 1; // must initialize silently with zero modal popup!
    assert(entry(imGetPrefs8, &parms, &openRec.fileinfo, &prefsRec) == malNoError);
    assert(customPrefs.magic == sraw::kPrefsMagicSRWP && customPrefs.use_as_shot_wb == 1U);

    // 5. imGetTimeInfo8
    imTimeInfoRec8 tcRec = {};
    tcRec.privatedata = infoRec.privatedata;
    assert(entry(imGetTimeInfo8, &parms, fileRef, &tcRec) == malNoError);
    assert(std::strlen(tcRec.orgtime) == 11);

    // 6. imGetSourceVideo in 32-bit float BGRA (full res) & 8-bit BGRA (1/2 proxy res)
    imFrameFormat req32f = {};
    req32f.inPixelFormat = PrPixelFormat_BGRA_4444_32f;
    req32f.inFrameWidth  = infoRec.vidInfo.imageWidth;
    req32f.inFrameHeight = infoRec.vidInfo.imageHeight;

    PPixHand out32f = nullptr;
    imSourceVideoRec srcRec = {};
    srcRec.inPrivateData     = infoRec.privatedata;
    srcRec.inFrameFormats    = &req32f;
    srcRec.inNumFrameFormats = 1;
    srcRec.inFrameTime       = 0;
    srcRec.outFrame          = &out32f;
    assert(entry(imGetSourceVideo, &parms, fileRef, &srcRec) == malNoError);
    assert(out32f != nullptr);

    auto *p32 = reinterpret_cast<MockPPix *>(out32f);
    const float *fpx = reinterpret_cast<const float *>(p32->data.data());
    float max_val = 0.0f;
    for (size_t i = 0; i < p32->data.size() / sizeof(float); i += 4) {
        max_val = std::max({max_val, fpx[i], fpx[i + 1], fpx[i + 2]});
        assert(std::isfinite(fpx[i]) && std::isfinite(fpx[i + 1]) && std::isfinite(fpx[i + 2]));
    }

    // 6b. Verify negative row_bytes PPix Metal GPU path produces bit-exact bottom-up memory layout vs positive row_bytes!
    g_mock_negative_row_bytes = true;
    PPixHand out32f_neg = nullptr;
    srcRec.outFrame = &out32f_neg;
    assert(entry(imGetSourceVideo, &parms, fileRef, &srcRec) == malNoError && out32f_neg != nullptr);
    g_mock_negative_row_bytes = false;
    auto *p32_neg = reinterpret_cast<MockPPix *>(out32f_neg);
    assert(p32_neg->row_bytes < 0 && p32_neg->data.size() == p32->data.size());
    assert(std::memcmp(p32_neg->data.data(), p32->data.data(), p32->data.size()) == 0);
    mock_DisposePPix(out32f_neg);
    mock_DisposePPix(out32f);

    // 6c. Verify Premiere playback format priority: when Premiere asks [BGRA_8u, BGRA_32f], importer honors BGRA_8u!
    imFrameFormat reqPlayList[2] = {};
    reqPlayList[0].inPixelFormat = PrPixelFormat_BGRA_4444_8u;
    reqPlayList[0].inFrameWidth  = infoRec.vidInfo.imageWidth;
    reqPlayList[0].inFrameHeight = infoRec.vidInfo.imageHeight;
    reqPlayList[1].inPixelFormat = PrPixelFormat_BGRA_4444_32f;
    reqPlayList[1].inFrameWidth  = infoRec.vidInfo.imageWidth;
    reqPlayList[1].inFrameHeight = infoRec.vidInfo.imageHeight;
    PPixHand outPlay8u = nullptr;
    srcRec.inFrameFormats    = reqPlayList;
    srcRec.inNumFrameFormats = 2;
    srcRec.outFrame          = &outPlay8u;
    assert(entry(imGetSourceVideo, &parms, fileRef, &srcRec) == malNoError && outPlay8u != nullptr);
    assert(reinterpret_cast<MockPPix *>(outPlay8u)->fmt == PrPixelFormat_BGRA_4444_8u);
    mock_DisposePPix(outPlay8u);
    srcRec.inFrameFormats    = &req32f;
    srcRec.inNumFrameFormats = 1;

    // Verify Source Settings -2.0 EV exposure pull-down changes 32f pixel output cleanly
    customPrefs.exposure_ev = -2.0f;
    customPrefs.revision   += 1U;
    PPixHand out32f_ev = nullptr;
    srcRec.prefs     = &customPrefs;
    srcRec.prefsSize = sizeof(customPrefs);
    srcRec.outFrame  = &out32f_ev;
    assert(entry(imGetSourceVideo, &parms, fileRef, &srcRec) == malNoError);
    assert(out32f_ev != nullptr);
    auto *p32_ev = reinterpret_cast<MockPPix *>(out32f_ev);
    const float *fpx_ev = reinterpret_cast<const float *>(p32_ev->data.data());
    float max_val_ev = 0.0f;
    for (size_t i = 0; i < p32_ev->data.size() / sizeof(float); i += 4) {
        max_val_ev = std::max({max_val_ev, fpx_ev[i], fpx_ev[i + 1], fpx_ev[i + 2]});
    }
    assert(max_val_ev < max_val * 0.75f);
    mock_DisposePPix(out32f_ev);
    srcRec.prefs     = nullptr;
    srcRec.prefsSize = 0;

    // Quiet file and verify auto-reopen during 1/2 proxy 8-bit decode + audio import!
    assert(entry(imQuietFile, &parms, &fileRef, infoRec.privatedata) == malNoError);

    imFrameFormat req8u = {};
    req8u.inPixelFormat = PrPixelFormat_BGRA_4444_8u;
    req8u.inFrameWidth  = infoRec.vidInfo.imageWidth / 2;
    req8u.inFrameHeight = infoRec.vidInfo.imageHeight / 2;
    PPixHand out8u = nullptr;
    srcRec.inFrameFormats = &req8u;
    srcRec.outFrame = &out8u;
    assert(entry(imGetSourceVideo, &parms, fileRef, &srcRec) == malNoError);
    assert(out8u != nullptr);
    mock_DisposePPix(out8u);

    // 7. imImportAudio7 (planar stereo 32-bit float)
    std::vector<float> ch0(1024, 0.0f), ch1(1024, 0.0f);
    float *bufs[2] = { ch0.data(), ch1.data() };
    imImportAudioRec7 audRec = {};
    audRec.position    = 0;
    audRec.size        = 1024;
    audRec.buffer      = bufs;
    audRec.privateData = infoRec.privatedata;
    assert(entry(imImportAudio7, &parms, fileRef, &audRec) == malNoError);
    float peak_l = 0.0f, peak_r = 0.0f;
    for (int i = 0; i < 1024; ++i) {
        assert(std::isfinite(ch0[i]) && std::isfinite(ch1[i]));
        peak_l = std::max(peak_l, std::fabs(ch0[i]));
        peak_r = std::max(peak_r, std::fabs(ch1[i]));
    }

    // 8. imCloseFile
    assert(entry(imCloseFile, &parms, &fileRef, infoRec.privatedata) == malNoError);
    ::dlclose(dl);

    std::printf("PLUGIN ABI TEST PASSED: %s (%dx%d 12-bit RDC6 + 48kHz WAV, max_32f=%.3f, audio_L=%.3f, audio_R=%.3f)\n",
                sraw_path.c_str(), infoRec.vidInfo.imageWidth, infoRec.vidInfo.imageHeight,
                max_val, peak_l, peak_r);
    return 0;
}

// ---------- Comprehensive Multi-Frame .SRAW Container, Bayer CFA, Tile-Seam, Color & Metal Parity QC Suite ----------

static int run_clip_qc_verification(const std::string &sraw_path) {
    int fd = ::open(sraw_path.c_str(), O_RDONLY);
    if (fd < 0) {
        std::perror("open");
        return 1;
    }
    sraw::ClipInfo ci;
    if (!sraw::parse_sraw_clip(fd, sraw_path, ci) || ci.frames.empty()) {
        std::fprintf(stderr, "QC FAIL: Invalid or empty SRAW v3 container: %s\n", sraw_path.c_str());
        ::close(fd);
        return 1;
    }

    const size_t nframes = ci.frames.size();
    const uint32_t expected_payload = (ci.raw_fmt == 4U)
        ? ((ci.width / 64U) * (ci.height / 2U) * 60U)
        : (ci.raw_fmt == 5U)
            ? ((ci.width / 64U) * (ci.height / 2U) * 64U)
            : (ci.raw_fmt == 6U)
                ? (ci.width * ci.height)
                : (ci.width * ci.height * 2U);

    // 1. Verify footer index FNV-1a checksum when present
    bool has_valid_footer_crc = false;
    if (ci.index_off >= ci.header_size && ci.index_off + 32ULL <= ci.file_size) {
        uint8_t ihdr[32];
        if (sraw::pread_exact(fd, ihdr, 32, ci.index_off) && sraw::is_valid_indx_magic(ihdr)) {
            uint32_t cnt = sraw::rd_u32(ihdr + 12);
            uint32_t tgb = sraw::rd_u32(ihdr + 20);
            uint64_t crc = sraw::rd_u64(ihdr + 24);
            uint64_t bsz = static_cast<uint64_t>(cnt) * 16ULL + tgb;
            if (cnt == nframes && ci.index_off + 32ULL + bsz <= ci.file_size) {
                std::vector<uint8_t> blob(static_cast<size_t>(bsz));
                if (sraw::pread_exact(fd, blob.data(), blob.size(), ci.index_off + 32ULL) &&
                    sraw::fnv1a_64(blob.data(), blob.size()) == crc) {
                    has_valid_footer_crc = true;
                }
            }
        }
    }

    // 2. All-frame FRM3 header, VSYNC monotonicity, duplicate-DMA guard, & Bayer Gr/Gb + chroma continuity scan
    struct PerFrameStat {
        bool     ok          = false;
        uint64_t ts_ns       = 0;
        uint64_t pay_hash    = 0;
        double   gr_gb_ratio = 1.0;
        double   rg_ratio    = 1.0;
        double   bg_ratio    = 1.0;
        double   mean_g_dn   = 0.0;
    };
    std::vector<PerFrameStat> fstats(nframes);
    PerFrameStat *p_fstats = fstats.data();
    const sraw::RdcTables &tbl = sraw::rdc_tables();

    auto audit_frame = [&](size_t f) {
        const sraw::FrameEntry &fe = ci.frames[f];
        if (ci.raw_fmt != 7U && fe.payload_len != expected_payload) return;
        if (ci.raw_fmt == 7U && fe.payload_len < 32U) return;
        uint8_t fhdr[64] = {0};
        if (!sraw::pread_exact(fd, fhdr, std::min<uint32_t>(64U, ci.frame_hdr_size), fe.file_offset)) return;
        if (sraw::rd_u32(fhdr + 0) != sraw::kFrameMagicFRM3) return;
        if (sraw::rd_u32(fhdr + 8) != fe.payload_len) return;

        std::vector<uint8_t> pay(fe.payload_len);
        if (!sraw::pread_exact(fd, pay.data(), pay.size(), fe.file_offset + ci.frame_hdr_size)) return;
        if (ci.raw_fmt == 7U && !sraw::validate_rdc7_header(pay.data(), pay.size(), ci.width, ci.height)) return;

        // Hash three 4 KB windows (top, middle, bottom) to catch stuck/torn DMA buffers across all frames
        uint64_t h = 0xCBF29CE484222325ULL;
        const size_t win = std::min<size_t>(4096U, pay.size());
        const size_t offs[3] = { 0U, (pay.size() - win) / 2U, pay.size() - win };
        for (size_t off : offs) {
            h ^= sraw::fnv1a_64(pay.data() + off, win);
            h *= 0x00000100000001B3ULL;
        }

        double sum_r = 0.0, sum_gr = 0.0, sum_gb = 0.0, sum_b = 0.0;
        long cnt = 0;
        uint32_t rows_half_act = ci.active_h / 2U;
        if (ci.raw_fmt == 4U || ci.raw_fmt == 5U || ci.raw_fmt == 6U) {
            uint32_t cols_tile = ci.width / 64U;
            uint32_t cols_act  = ci.active_w / 64U;
            uint32_t tbytes    = (ci.raw_fmt == 4U) ? 60U : ((ci.raw_fmt == 5U) ? 64U : 128U);
            uint16_t r0[64], r1[64];
            for (uint32_t rh = 8U; rh + 8U < rows_half_act; rh += 16U) {
                const uint8_t *rs = pay.data() + static_cast<size_t>(rh) * cols_tile * tbytes;
                for (uint32_t ct = 1U; ct + 1U < cols_act; ct += 3U) {
                    const uint8_t *tp = rs + ct * tbytes;
                    if (ci.raw_fmt == 4U) {
                        sraw::decode_rdc4_lt_half30(tp + 0U,  r0, false, tbl);
                        sraw::decode_rdc4_lt_half30(tp + 30U, r1, true,  tbl);
                    } else if (ci.raw_fmt == 5U) {
                        sraw::decode_rdc5_lt_half32(tp + 0U,  r0, false, tbl);
                        sraw::decode_rdc5_lt_half32(tp + 32U, r1, true,  tbl);
                    } else {
                        uint8_t h0[64], h1[64];
                        for (int blk = 0; blk < 8; ++blk) {
                            std::memcpy(h0 + blk * 8, tp + blk * 16 + 0, 8);
                            std::memcpy(h1 + blk * 8, tp + blk * 16 + 8, 8);
                        }
                        sraw::decode_rdc6_half64(h0, r0, false, tbl);
                        sraw::decode_rdc6_half64(h1, r1, true,  tbl);
                    }
                    for (int x = 0; x < 64; x += 4) {
                        double vr  = std::max(0.0, static_cast<double>(r0[x])     - static_cast<double>(ci.black_level));
                        double vgr = std::max(0.0, static_cast<double>(r0[x + 1]) - static_cast<double>(ci.black_level));
                        double vgb = std::max(0.0, static_cast<double>(r1[x])     - static_cast<double>(ci.black_level));
                        double vb  = std::max(0.0, static_cast<double>(r1[x + 1]) - static_cast<double>(ci.black_level));
                        if (vgr < 60000.0 && vgb < 60000.0) {
                            sum_r  += vr;
                            sum_gr += vgr;
                            sum_gb += vgb;
                            sum_b  += vb;
                            ++cnt;
                        }
                    }
                }
            }
        } else if (ci.raw_fmt == 7U) {
            uint32_t cols_tile = ci.width / 64U;
            std::vector<uint16_t> r0(ci.width), r1(ci.width);
            for (uint32_t rh = 8U; rh + 8U < rows_half_act; rh += 16U) {
                uint32_t off0 = sraw::rd_u32(pay.data() + 16U + rh * 4U);
                uint32_t off1 = sraw::rd_u32(pay.data() + 16U + (rh + 1U) * 4U);
                sraw::decode_rdc7_row(pay.data() + off0, off1 - off0, cols_tile, tbl, r0.data(), r1.data());
                for (uint32_t x = 64U; x + 64U < ci.active_w; x += 12U) {
                    uint32_t xe = x & ~1U;
                    double vr  = std::max(0.0, static_cast<double>(r0[xe])      - static_cast<double>(ci.black_level));
                    double vgr = std::max(0.0, static_cast<double>(r0[xe + 1U]) - static_cast<double>(ci.black_level));
                    double vgb = std::max(0.0, static_cast<double>(r1[xe])      - static_cast<double>(ci.black_level));
                    double vb  = std::max(0.0, static_cast<double>(r1[xe + 1U]) - static_cast<double>(ci.black_level));
                    if (vgr < 60000.0 && vgb < 60000.0) {
                        sum_r  += vr;
                        sum_gr += vgr;
                        sum_gb += vgb;
                        sum_b  += vb;
                        ++cnt;
                    }
                }
            }
        } else {
            uint32_t cols_half = ci.width / 2U;
            uint32_t cols_act  = ci.active_w / 2U;
            for (uint32_t rh = 8U; rh + 8U < rows_half_act; rh += 16U) {
                const uint8_t *rs = pay.data() + static_cast<size_t>(rh) * cols_half * 8U;
                for (uint32_t ch = 4U; ch + 4U < cols_act; ch += 16U) {
                    const uint8_t *sp = rs + ch * 8U;
                    sum_r  += std::max(0.0, static_cast<double>(sraw::rd_u16(sp + 0)) - static_cast<double>(ci.black_level));
                    sum_gr += std::max(0.0, static_cast<double>(sraw::rd_u16(sp + 2)) - static_cast<double>(ci.black_level));
                    sum_gb += std::max(0.0, static_cast<double>(sraw::rd_u16(sp + 4)) - static_cast<double>(ci.black_level));
                    sum_b  += std::max(0.0, static_cast<double>(sraw::rd_u16(sp + 6)) - static_cast<double>(ci.black_level));
                    ++cnt;
                }
            }
        }

        PerFrameStat st;
        st.ok          = (cnt > 0);
        st.ts_ns       = sraw::rd_u64(fhdr + 16);
        st.pay_hash    = h;
        double g_mean  = 0.5 * (sum_gr + sum_gb);
        st.gr_gb_ratio = (sum_gb > 100.0) ? (sum_gr / sum_gb) : 1.0;
        st.rg_ratio    = (g_mean > 100.0) ? (sum_r / g_mean) : 1.0;
        st.bg_ratio    = (g_mean > 100.0) ? (sum_b / g_mean) : 1.0;
        st.mean_g_dn   = (cnt > 0) ? (g_mean / static_cast<double>(cnt)) : 0.0;
        p_fstats[f]    = st;
    };

#ifdef __APPLE__
    dispatch_apply(nframes, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t f) {
        audit_frame(f);
    });
#else
    for (size_t f = 0; f < nframes; ++f) audit_frame(f);
#endif

    size_t bad_frames = 0, dup_dma_frames = 0, non_mono_ts = 0;
    double min_gr_gb = 99.0, max_gr_gb = 0.0, sum_gr_gb = 0.0;
    double max_temporal_rg_step = 0.0, max_temporal_bg_step = 0.0;
    double min_dt_ms = 1e9, max_dt_ms = 0.0;

    for (size_t f = 0; f < nframes; ++f) {
        if (!fstats[f].ok) { ++bad_frames; continue; }
        min_gr_gb = std::min(min_gr_gb, fstats[f].gr_gb_ratio);
        max_gr_gb = std::max(max_gr_gb, fstats[f].gr_gb_ratio);
        sum_gr_gb += fstats[f].gr_gb_ratio;
        if (f > 0 && fstats[f - 1].ok) {
            if (fstats[f].pay_hash == fstats[f - 1].pay_hash) ++dup_dma_frames;
            if (fstats[f].ts_ns > 0 && fstats[f - 1].ts_ns > 0) {
                if (fstats[f].ts_ns <= fstats[f - 1].ts_ns) {
                    ++non_mono_ts;
                } else {
                    double dt = static_cast<double>(fstats[f].ts_ns - fstats[f - 1].ts_ns) * 1e-6;
                    min_dt_ms = std::min(min_dt_ms, dt);
                    max_dt_ms = std::max(max_dt_ms, dt);
                }
            }
            max_temporal_rg_step = std::max(max_temporal_rg_step, std::fabs(fstats[f].rg_ratio - fstats[f - 1].rg_ratio));
            max_temporal_bg_step = std::max(max_temporal_bg_step, std::fabs(fstats[f].bg_ratio - fstats[f - 1].bg_ratio));
        }
    }
    if (min_dt_ms > 1e8) min_dt_ms = 0.0;

    // 3. Full-frame 32-bit float Render QC (NaN/Inf, Shadow Neutrality, 64-px Tile Seam Continuity, & Metal==CPU Parity at 1/1, 1/2, 1/4)
    std::vector<size_t> keyframes = { 0U, nframes / 4U, nframes / 2U, (3U * nframes) / 4U, nframes - 1U };
    keyframes.erase(std::unique(keyframes.begin(), keyframes.end()), keyframes.end());

    const uint32_t aw = ci.active_w, ah = ci.active_h;
    const bool wb_pre = ((ci.color_hint & 1U) != 0U);
    const sraw::ColorOutputMode cm = ((ci.color_hint & 4U) != 0U)
                                         ? sraw::COLOR_SLOG3_SGAMUT3_CINE
                                         : sraw::COLOR_REC709_SCENE;

    size_t non_finite_vals = 0;
    double max_shadow_cast = 0.0;
    double max_seam_ratio  = 0.0;
    double max_gpu_rmse_1x = 0.0, max_gpu_diff_1x = 0.0;
    double max_gpu_rmse_2x = 0.0, max_gpu_diff_2x = 0.0;
    double max_gpu_rmse_4x = 0.0, max_gpu_diff_4x = 0.0;

    std::vector<uint16_t> bayer(static_cast<size_t>(ci.width) * ci.height);
    for (size_t kf : keyframes) {
        const sraw::FrameEntry &fe = ci.frames[kf];
        std::vector<uint8_t> pay(fe.payload_len);
        if (!sraw::pread_exact(fd, pay.data(), pay.size(), fe.file_offset + ci.frame_hdr_size) ||
            !sraw::decode_bayer_u16(pay.data(), pay.size(), ci.width, ci.height, ci.raw_fmt, bayer.data())) {
            ++bad_frames;
            continue;
        }

        const uint32_t scales[3][2] = {
            { aw, ah },
            { std::max(2U, (aw / 2U) & ~1U), std::max(2U, (ah / 2U) & ~1U) },
            { std::max(2U, (aw / 4U) & ~1U), std::max(2U, (ah / 4U) & ~1U) }
        };

        for (int si = 0; si < 3; ++si) {
            uint32_t dw = scales[si][0], dh = scales[si][1];
            std::vector<float> cpu_img(static_cast<size_t>(dw) * dh * 4U, 0.0f);
            sraw::debayer_to_bgra(
                bayer.data(), ci.width, aw, ah,
                ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                reinterpret_cast<uint8_t *>(cpu_img.data()), static_cast<int32_t>(dw * 16U),
                dw, dh, true, false, wb_pre, nullptr, false, ci.iso);

            if (si == 0) {
                double sh_r = 0.0, sh_g = 0.0, sh_b = 0.0;
                long sh_cnt = 0;
                double seam_chroma_jump = 0.0, inner_chroma_jump = 0.0;
                long seam_cnt = 0, inner_cnt = 0;

                for (uint32_t y = 4U; y + 4U < dh; y += 2U) {
                    const float *row = cpu_img.data() + static_cast<size_t>(y) * dw * 4U;
                    for (uint32_t x = 0U; x < dw; ++x) {
                        float b = row[x * 4U + 0U];
                        float g = row[x * 4U + 1U];
                        float r = row[x * 4U + 2U];
                        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                            ++non_finite_vals;
                            continue;
                        }
                        float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                        if (lum > 0.0001f && lum < 0.035f) {
                            sh_r += r; sh_g += g; sh_b += b;
                            ++sh_cnt;
                        }
                        if (x >= 64U && x + 64U < dw) {
                            uint32_t xm = x & 63U;
                            if (xm == 0U || xm == 32U) {
                                float b_prev = row[(x - 1U) * 4U + 0U];
                                float g_prev = row[(x - 1U) * 4U + 1U];
                                float r_prev = row[(x - 1U) * 4U + 2U];
                                float d_rg = std::fabs((r - g) - (r_prev - g_prev));
                                float d_bg = std::fabs((b - g) - (b_prev - g_prev));
                                if (xm == 0U) { seam_chroma_jump += d_rg + d_bg; ++seam_cnt; }
                                else          { inner_chroma_jump += d_rg + d_bg; ++inner_cnt; }
                            }
                        }
                    }
                }
                if (sh_cnt >= 200) {
                    double mr = sh_r / sh_cnt, mg = sh_g / sh_cnt, mb = sh_b / sh_cnt;
                    double cast = std::max(std::fabs(mr - mg), std::fabs(mb - mg));
                    max_shadow_cast = std::max(max_shadow_cast, cast);
                }
                if (seam_cnt > 0 && inner_cnt > 0) {
                    double sr = ((seam_chroma_jump / seam_cnt) + 0.00035) / ((inner_chroma_jump / inner_cnt) + 0.00035);
                    max_seam_ratio = std::max(max_seam_ratio, sr);
                }
            }

    #ifdef __APPLE__
        assert(sraw::metal_is_available());
#endif
        if (sraw::metal_is_available()) {
                std::vector<float> gpu_img(static_cast<size_t>(dw) * dh * 4U, 0.0f);
                uint64_t kf_key = (static_cast<uint64_t>(kf) + 1ULL) * 0x517CC1B727220A95ULL;
                if (!sraw::metal_decode_and_debayer_to_bgra(
                        fd, fe.file_offset + ci.frame_hdr_size, fe.payload_len, pay.data(),
                        ci.raw_fmt, kf_key, ci.width, ci.height, aw, ah,
                        ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                        reinterpret_cast<uint8_t *>(gpu_img.data()), static_cast<int32_t>(dw * 16U),
                        dw, dh, true, false, wb_pre, nullptr, false, ci.iso)) {
                    std::fprintf(stderr, "QC FAIL: Metal GPU unpack+debayer failed on frame %zu (%ux%u)\n", kf, dw, dh);
                    ::close(fd);
                    return 1;
                }
                double sq_sum = 0.0, mdiff = 0.0;
                for (size_t i = 0; i < cpu_img.size(); ++i) {
                    double d = std::fabs(static_cast<double>(cpu_img[i]) - static_cast<double>(gpu_img[i]));
                    sq_sum += d * d;
                    if (d > mdiff) mdiff = d;
                }
                double rmse = std::sqrt(sq_sum / static_cast<double>(cpu_img.size()));
                if (si == 0) { max_gpu_rmse_1x = std::max(max_gpu_rmse_1x, rmse); max_gpu_diff_1x = std::max(max_gpu_diff_1x, mdiff); }
                if (si == 1) { max_gpu_rmse_2x = std::max(max_gpu_rmse_2x, rmse); max_gpu_diff_2x = std::max(max_gpu_diff_2x, mdiff); }
                if (si == 2) { max_gpu_rmse_4x = std::max(max_gpu_rmse_4x, rmse); max_gpu_diff_4x = std::max(max_gpu_diff_4x, mdiff); }
            }
        }
    }

    // 4. Audio stream readability & sync duration check
    bool audio_ok = true;
    double aud_dur_s = 0.0;
    double vid_dur_s = (static_cast<double>(nframes) * ci.fps_den) / std::max(1U, ci.fps_num);
    if (ci.has_any_audio()) {
        aud_dur_s = static_cast<double>(ci.effective_audio_frames()) / std::max(1U, ci.effective_audio_sr());
        uint16_t ach = ci.effective_audio_channels();
        std::vector<std::vector<float>> bufs(ach, std::vector<float>(4096, 0.0f));
        std::vector<float *> ptrs(ach);
        for (uint16_t c = 0; c < ach; ++c) ptrs[c] = bufs[c].data();
        if (!sraw::read_clip_audio_planar_f32(fd, ci, 0, 4096, ptrs.data(), ach)) {
            audio_ok = false;
        }
        for (uint16_t c = 0; c < ach; ++c) {
            for (float s : bufs[c]) {
                if (!std::isfinite(s)) audio_ok = false;
            }
        }
    }
    ::close(fd);

    double avg_gr_gb = (nframes > bad_frames) ? (sum_gr_gb / static_cast<double>(nframes - bad_frames)) : 0.0;
    bool cfa_ok    = (avg_gr_gb >= 0.975 && avg_gr_gb <= 1.025);
    bool shadow_ok = (max_shadow_cast <= 0.012);
    bool seam_ok   = (max_seam_ratio <= 1.35);
    bool gpu_ok    = (!sraw::metal_is_available() ||
                      (max_gpu_rmse_1x < 1.5e-3 && max_gpu_rmse_2x < 1.5e-3 && max_gpu_rmse_4x < 1.5e-3));
    bool all_ok    = (bad_frames == 0 && non_finite_vals == 0 && non_mono_ts == 0 &&
                      cfa_ok && shadow_ok && seam_ok && gpu_ok && audio_ok);

    const char *fstr = (ci.raw_fmt == 4U) ? "RDC4-LT"
                     : (ci.raw_fmt == 5U) ? "RDC5-LTv2"
                     : (ci.raw_fmt == 6U) ? "RDC6-HQ"
                     : (ci.raw_fmt == 7U) ? "RDC7-LTv3" : "RAW16";
    std::printf("SRAW QC %s: %s\n"
                "  Container : %s v%u | %ux%u (active %ux%u) | %s %u-bit | %zu frames @ %.3f fps (%.2fs) | FooterCRC=%s\n"
                "  Exposure  : ISO %u | Shutter %u/%us | Resolved WB %u K | Black=%u White=%u | Mode=%s\n"
                "  Stream QC : ValidFrames=%zu/%zu | DupDMA=%zu | NonMonoTS=%zu | VSYNC dt=[%.2f .. %.2f ms]\n"
                "  Bayer CFA : Gr/Gb avg=%.4f [%.4f .. %.4f] | MaxTemporalChromaStep d(R/G)=%.4f d(B/G)=%.4f\n"
                "  Image QC  : NonFinite=%zu | ShadowMaxCast=%.5f (<=0.012) | 64pxTileSeamRatio=%.3f (<=1.35)\n"
                "  Metal==CPU: 1/1 RMSE=%.6f (max=%.5f) | 1/2 RMSE=%.6f (max=%.5f) | 1/4 RMSE=%.6f (max=%.5f)\n"
                "  Audio QC  : %s (video=%.2fs, audio=%.2fs)\n",
                all_ok ? "PASSED" : "FAILED",
                sraw_path.c_str(),
                ci.magic, ci.version, ci.width, ci.height, ci.active_w, ci.active_h,
                fstr, ci.bit_depth, nframes, static_cast<double>(ci.fps_num) / ci.fps_den, vid_dur_s,
                has_valid_footer_crc ? "OK" : "SCAN",
                ci.iso, ci.shutter_num, ci.shutter_den, ci.wb_kelvin, ci.black_level, ci.white_level,
                ((ci.color_hint & 4U) != 0U) ? "S-Log3" : "S-Cinetone/Rec.709",
                nframes - bad_frames, nframes, dup_dma_frames, non_mono_ts, min_dt_ms, max_dt_ms,
                avg_gr_gb, min_gr_gb, max_gr_gb, max_temporal_rg_step, max_temporal_bg_step,
                non_finite_vals, max_shadow_cast, max_seam_ratio,
                max_gpu_rmse_1x, max_gpu_diff_1x,
                max_gpu_rmse_2x, max_gpu_diff_2x,
                max_gpu_rmse_4x, max_gpu_diff_4x,
                ci.has_any_audio() ? (audio_ok ? "OK" : "FAIL") : "NONE", vid_dur_s, aud_dur_s);

    return all_ok ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--self-test") == 0) {
        std::string tmp_sraw = "/tmp/a7s3_unit_test.sraw";
        std::string tmp_trunc = "/tmp/a7s3_powerloss_test.sraw";
        std::string tmp_lt = "/tmp/a7s3_lt_unit_test.sraw";
        std::string tmp_aud_idx = "/tmp/a7s3_aud3_idx_test.sraw";
        std::string tmp_aud_trunc = "/tmp/a7s3_aud3_powerloss_test.sraw";
        std::string tmp_dng = "/tmp/a7s3_test_frame0.dng";
        std::string tmp_ext_wav = "/tmp/a7s3_extracted.wav";
        assert(generate_test_sraw(tmp_sraw, 640, 428, 6, true, 6U, false));
        assert(generate_test_sraw(tmp_trunc, 640, 428, 4, false, 6U, false));
        assert(generate_test_sraw(tmp_lt, 640, 428, 4, true, 4U, false));
        assert(generate_test_sraw(tmp_aud_idx, 640, 428, 5, true, 4U, true));
        assert(generate_test_sraw(tmp_aud_trunc, 640, 428, 4, false, 4U, true));

        // Verify RDC4-LT + Metal GPU vs CPU GCD parity + CinemaDNG 1.4 export
        int fd_lt = ::open(tmp_lt.c_str(), O_RDONLY);
        assert(fd_lt >= 0);
        sraw::ClipInfo c_lt;
        assert(sraw::parse_sraw_clip(fd_lt, tmp_lt, c_lt) && c_lt.raw_fmt == 4U && c_lt.frames.size() == 4U);
        std::vector<uint8_t> lt_raw(c_lt.frames[0].payload_len);
        assert(sraw::pread_exact(fd_lt, lt_raw.data(), lt_raw.size(), c_lt.frames[0].file_offset + c_lt.frame_hdr_size));
        std::vector<uint16_t> lt_bayer(640U * 428U);
        assert(sraw::decode_bayer_u16(lt_raw.data(), lt_raw.size(), 640U, 428U, 4U, lt_bayer.data()));
        assert(sraw::write_cinemadng_frame(lt_bayer.data(), 640U, c_lt, 0U, nullptr, tmp_dng));

#ifdef __APPLE__
        assert(sraw::metal_is_available());
#endif
        if (sraw::metal_is_available()) {
            std::vector<float> cpu_f32(640U * 428U * 4U, 0.0f);
            std::vector<float> gpu_f32(640U * 428U * 4U, 0.0f);
            sraw::RawDecodeSettings st{};
            sraw::init_default_raw_settings(st, 5500U);
            st.use_as_shot_wb = 0U;
            st.wb_kelvin      = 4300.0f;
            st.wb_tint        = 15.0f;
            st.exposure_ev    = 0.75f;
            sraw::debayer_to_bgra(lt_bayer.data(), 640U, 640U, 428U, 512U, 65535U, 5500U,
                                  sraw::COLOR_SLOG3_SGAMUT3_CINE,
                                  reinterpret_cast<uint8_t *>(cpu_f32.data()), 640 * 16,
                                  640U, 428U, true, true, false, &st, false);
            assert(sraw::metal_debayer_to_bgra(lt_bayer.data(), 640U, 640U, 428U, 512U, 65535U, 5500U,
                                               sraw::COLOR_SLOG3_SGAMUT3_CINE,
                                               reinterpret_cast<uint8_t *>(gpu_f32.data()), 640 * 16,
                                               640U, 428U, true, true, false, &st, false));
            float max_diff = 0.0f;
            for (size_t i = 0; i < cpu_f32.size(); ++i) {
                max_diff = std::max(max_diff, std::fabs(cpu_f32[i] - gpu_f32[i]));
            }
            assert(max_diff < 1.5e-3f);

            // Verify .cube 3D LUT parsing + CPU GCD vs Metal GPU MTLTextureType3D trilinear parity!
            std::string tmp_cube = "/tmp/a7s3_unit_test_lut.cube";
            {
                FILE *cf = std::fopen(tmp_cube.c_str(), "wb");
                assert(cf != nullptr);
                std::fprintf(cf, "TITLE \"A7S3 Test S-Curve Warm Grade\"\n");
                std::fprintf(cf, "DOMAIN_MIN 0.0 0.0 0.0\n");
                std::fprintf(cf, "DOMAIN_MAX 1.0 1.0 1.0\n");
                std::fprintf(cf, "LUT_3D_SIZE 9\n");
                for (int bi = 0; bi < 9; ++bi) {
                    for (int gi = 0; gi < 9; ++gi) {
                        for (int ri = 0; ri < 9; ++ri) {
                            float rf = ri / 8.0f, gf = gi / 8.0f, bf = bi / 8.0f;
                            auto scurve = [](float u) { return u * u * (3.0f - 2.0f * u); };
                            float ro = std::clamp(scurve(rf) * 1.06f, 0.0f, 1.0f);
                            float go = std::clamp(scurve(gf) * 0.99f, 0.0f, 1.0f);
                            float bo = std::clamp(scurve(bf) * 0.90f, 0.0f, 1.0f);
                            std::fprintf(cf, "%.6f %.6f %.6f\n", ro, go, bo);
                        }
                    }
                }
                std::fclose(cf);
            }
            st.lut_enabled   = 1U;
            st.lut_intensity = 0.85f;
            std::strncpy(st.lut_path, tmp_cube.c_str(), sizeof(st.lut_path) - 1U);

            std::vector<float> cpu_lut(640U * 428U * 4U, 0.0f);
            std::vector<float> gpu_lut(640U * 428U * 4U, 0.0f);
            sraw::debayer_to_bgra(lt_bayer.data(), 640U, 640U, 428U, 512U, 65535U, 5500U,
                                  sraw::COLOR_SLOG3_SGAMUT3_CINE,
                                  reinterpret_cast<uint8_t *>(cpu_lut.data()), 640 * 16,
                                  640U, 428U, true, true, false, &st, false);
            assert(sraw::metal_debayer_to_bgra(lt_bayer.data(), 640U, 640U, 428U, 512U, 65535U, 5500U,
                                               sraw::COLOR_SLOG3_SGAMUT3_CINE,
                                               reinterpret_cast<uint8_t *>(gpu_lut.data()), 640 * 16,
                                               640U, 428U, true, true, false, &st, false));
            float max_lut_diff = 0.0f;
            float max_lut_effect = 0.0f;
            for (size_t i = 0; i < cpu_lut.size(); ++i) {
                max_lut_diff   = std::max(max_lut_diff,   std::fabs(cpu_lut[i] - gpu_lut[i]));
                max_lut_effect = std::max(max_lut_effect, std::fabs(cpu_lut[i] - cpu_f32[i]));
            }
            assert(max_lut_effect > 0.02f); // confirm 3D LUT altered grading
            assert(max_lut_diff < 2.5e-3f); // confirm RGBA16Float 3D texture trilinear parity
            ::unlink(tmp_cube.c_str());

            // Verify 64-byte v1 RawDecodeSettings backward compatibility
            uint8_t v1_blob[64] = {0};
            sraw::wr_u32(v1_blob + 0, sraw::kPrefsMagicSRWP);
            sraw::wr_u32(v1_blob + 4, 1U); // version = 1
            sraw::wr_u32(v1_blob + 8, 2U); // S-Log3
            float ev_v1 = 1.25f;
            std::memcpy(v1_blob + 12, &ev_v1, sizeof(float));
            sraw::RawDecodeSettings up_v2{};
            assert(sraw::unpack_raw_settings(v1_blob, 64, 5500U, up_v2));
            assert(up_v2.version == 2U && up_v2.color_space == 2U && std::fabs(up_v2.exposure_ev - 1.25f) < 1e-5f && up_v2.lut_enabled == 0U);
        }
        ::close(fd_lt);
        ::unlink(tmp_lt.c_str());
        ::unlink(tmp_dng.c_str());

        // Verify RDC5 (SRAW LT v2, 64 B/tile) & RDC7 (SRAW LT v3, VBR ~28 B/tile) round-trip + Metal GPU unpack bit-exact parity!
        std::string tmp_lt5 = "/tmp/a7s3_lt5_test.sraw";
        assert(generate_test_sraw(tmp_lt5, 640, 428, 3, true, 5U, true, false));
        int fd_lt5 = ::open(tmp_lt5.c_str(), O_RDONLY);
        assert(fd_lt5 >= 0);
        sraw::ClipInfo ci_lt5;
        assert(sraw::parse_sraw_clip(fd_lt5, tmp_lt5, ci_lt5) && ci_lt5.raw_fmt == 5U && ci_lt5.frames.size() == 3U);
        {
            std::vector<uint8_t> pay5(ci_lt5.frames[0].payload_len);
            assert(sraw::pread_exact(fd_lt5, pay5.data(), pay5.size(), ci_lt5.frames[0].file_offset + ci_lt5.frame_hdr_size));
            std::vector<uint16_t> bay5(static_cast<size_t>(ci_lt5.width) * ci_lt5.height, 0U);
            assert(sraw::decode_bayer_u16(pay5.data(), pay5.size(), ci_lt5.width, ci_lt5.height, 5U, bay5.data()));
    #ifdef __APPLE__
        assert(sraw::metal_is_available());
#endif
        if (sraw::metal_is_available()) {
                std::vector<uint16_t> gpu_bay5(bay5.size(), 0U);
                assert(sraw::metal_unpack_bayer_u16(pay5.data(), pay5.size(), ci_lt5.width, ci_lt5.height, 5U, gpu_bay5.data()));
                assert(bay5 == gpu_bay5); // 100% bit-identical RDC5 GPU unpack!
            }
        }
        ::close(fd_lt5);
        ::unlink(tmp_lt5.c_str());

        std::string tmp_lt7 = "/tmp/a7s3_lt7_test.sraw";
        std::string tmp_lt7_trunc = "/tmp/a7s3_lt7_powerloss.sraw";
        assert(generate_test_sraw(tmp_lt7, 640, 428, 4, true, 7U, true, false));
        assert(generate_test_sraw(tmp_lt7_trunc, 640, 428, 3, false, 7U, true, false));
        int fd_lt7 = ::open(tmp_lt7.c_str(), O_RDONLY);
        int fd_lt7_t = ::open(tmp_lt7_trunc.c_str(), O_RDONLY);
        assert(fd_lt7 >= 0 && fd_lt7_t >= 0);
        sraw::ClipInfo ci_lt7, ci_lt7_t;
        assert(sraw::parse_sraw_clip(fd_lt7, tmp_lt7, ci_lt7) && ci_lt7.raw_fmt == 7U && ci_lt7.frames.size() == 4U);
        assert(sraw::parse_sraw_clip(fd_lt7_t, tmp_lt7_trunc, ci_lt7_t) && ci_lt7_t.raw_fmt == 7U && ci_lt7_t.frames.size() == 3U);
        {
            std::vector<uint8_t> pay7(ci_lt7.frames[0].payload_len);
            assert(sraw::pread_exact(fd_lt7, pay7.data(), pay7.size(), ci_lt7.frames[0].file_offset + ci_lt7.frame_hdr_size));
            std::vector<uint16_t> bay7(static_cast<size_t>(ci_lt7.width) * ci_lt7.height, 0U);
            assert(sraw::decode_bayer_u16(pay7.data(), pay7.size(), ci_lt7.width, ci_lt7.height, 7U, bay7.data()));
    #ifdef __APPLE__
        assert(sraw::metal_is_available());
#endif
        if (sraw::metal_is_available()) {
                std::vector<uint16_t> gpu_bay7(bay7.size(), 0U);
                assert(sraw::metal_unpack_bayer_u16(pay7.data(), pay7.size(), ci_lt7.width, ci_lt7.height, 7U, gpu_bay7.data()));
                assert(bay7 == gpu_bay7); // 100% bit-identical RDC7 32-lane SIMD-group GPU unpack!

                // Verify cold + cached 8-slot LRU GPU decode+debayer & zero-copy page-aligned output
                const size_t page_sz = static_cast<size_t>(::getpagesize());
                const size_t out_bytes = 640U * 428U * 16U;
                const size_t aligned_bytes = (out_bytes + page_sz - 1U) & ~(page_sz - 1U);
                void *zc_mem = nullptr;
                assert(::posix_memalign(&zc_mem, page_sz, aligned_bytes) == 0 && zc_mem != nullptr);
                std::memset(zc_mem, 0, aligned_bytes);
                uint64_t tkey = 0x777712345678ABCDULL;
                assert(sraw::metal_decode_and_debayer_to_bgra(
                    fd_lt7, ci_lt7.frames[0].file_offset + ci_lt7.frame_hdr_size, ci_lt7.frames[0].payload_len, nullptr,
                    7U, tkey, 640U, 428U, 640U, 428U, 512U, 65535U, 5500U, sraw::COLOR_REC709_SCENE,
                    static_cast<uint8_t *>(zc_mem), 640 * 16, 640U, 428U, true, false, false, nullptr, false));
                // Hit 8-slot GPU cache with fd = -1 (proving 0 disk I/O on cache hit!)
                std::vector<float> cached_out(640U * 428U * 4U, 0.0f);
                assert(sraw::metal_decode_and_debayer_to_bgra(
                    -1, 0ULL, 0U, nullptr,
                    7U, tkey, 640U, 428U, 640U, 428U, 512U, 65535U, 5500U, sraw::COLOR_REC709_SCENE,
                    reinterpret_cast<uint8_t *>(cached_out.data()), 640 * 16, 640U, 428U, true, false, false, nullptr, false));
                const float *zcf = static_cast<const float *>(zc_mem);
                for (size_t i = 0; i < cached_out.size(); ++i) {
                    assert(std::fabs(zcf[i] - cached_out[i]) < 1e-6f);
                }
                std::free(zc_mem);
            }
        }
        ::close(fd_lt7);
        ::close(fd_lt7_t);
        ::unlink(tmp_lt7.c_str());
        ::unlink(tmp_lt7_trunc.c_str());

        // Verify 200 Hz IMU Gyroscope + Live Camera Metadata + Gyroflow v1.3 (.gcsv) export!
        std::string tmp_gyro = "/tmp/a7s3_gyro_test.sraw";
        std::string tmp_gcsv = "/tmp/a7s3_gyro_test.gcsv";
        assert(generate_test_sraw(tmp_gyro, 640, 428, 5, true, 4U, true, true));
        int fdg = ::open(tmp_gyro.c_str(), O_RDONLY);
        assert(fdg >= 0);
        sraw::ClipInfo cg;
        assert(sraw::parse_sraw_clip(fdg, tmp_gyro, cg));
        assert(cg.total_gyro_samples == 40ULL);
        assert(cg.iso == 800U && cg.shutter_angle_mdeg == 180000U && (cg.color_hint & 4U) != 0U);
        assert(cg.has_ext_meta && cg.f_number_x100 == 180U && cg.focal_length_x100 == 2000U &&
               cg.focus_distance_mm == 850U && cg.base_iso == 800U && cg.exposure_index == 400U &&
               cg.ibis_mode == 2U && std::strcmp(cg.lens_model, "FE 20mm F1.8 G") == 0 &&
               std::strcmp(cg.gamma_equation, "s-log3-cine") == 0 &&
               std::strcmp(cg.color_primaries, "s-gamut3-cine") == 0 &&
               std::fabs(cg.cine_ei_ev_offset() - (-1.0f)) < 1e-4f);
        {
            // Verify DNG 1.4 ExifIFD (0x8769) + Dual-Illuminant Calibration + LensModel export!
            std::string tmp_ext_dng = "/tmp/a7s3_ext_meta_test.dng";
            std::vector<uint16_t> dng_bayer(640U * 428U, 2048U);
            assert(sraw::write_cinemadng_frame(dng_bayer.data(), 640U, cg, 0U, nullptr, tmp_ext_dng));
            int dfd = ::open(tmp_ext_dng.c_str(), O_RDONLY);
            assert(dfd >= 0);
            uint8_t dhdr[2048] = {0};
            ssize_t dgot = ::pread(dfd, dhdr, sizeof(dhdr), 0);
            ::close(dfd);
            ::unlink(tmp_ext_dng.c_str());
            assert(dgot >= 512 && dhdr[0] == 'I' && dhdr[1] == 'I');
            uint32_t ifd0 = sraw::rd_u32(dhdr + 4U);
            uint16_t n0   = sraw::rd_u16(dhdr + ifd0);
            uint32_t exif_off = 0U;
            bool saw_cm1 = false, saw_cm2 = false, saw_ill1 = false, saw_ill2 = false, saw_tstop = false;
            for (uint16_t i = 0; i < n0; ++i) {
                const uint8_t *ep = dhdr + ifd0 + 2U + i * 12U;
                uint16_t tag = sraw::rd_u16(ep);
                if (i > 0) assert(tag > sraw::rd_u16(ep - 12U)); // Strictly ascending TIFF IFD0 tag order
                if (tag == 34665U) exif_off = sraw::rd_u32(ep + 8U);
                if (tag == 50721U) saw_cm1 = true;
                if (tag == 50722U) saw_cm2 = true;
                if (tag == 50778U && sraw::rd_u16(ep + 8U) == 17U) saw_ill1 = true;
                if (tag == 50779U && sraw::rd_u16(ep + 8U) == 21U) saw_ill2 = true;
                if (tag == 51058U) saw_tstop = true;
            }
            assert(exif_off > ifd0 && exif_off + 64U < static_cast<uint32_t>(dgot));
            assert(saw_cm1 && saw_cm2 && saw_ill1 && saw_ill2 && saw_tstop);
            uint16_t ne = sraw::rd_u16(dhdr + exif_off);
            bool saw_fnum = false, saw_flen = false, saw_rei = false, saw_lens = false;
            for (uint16_t i = 0; i < ne; ++i) {
                const uint8_t *ep = dhdr + exif_off + 2U + i * 12U;
                uint16_t tag = sraw::rd_u16(ep);
                if (i > 0) assert(tag > sraw::rd_u16(ep - 12U)); // Strictly ascending ExifIFD tag order
                if (tag == 33437U) saw_fnum = true;
                if (tag == 34866U && sraw::rd_u32(ep + 8U) == 400U) saw_rei = true;
                if (tag == 37386U) saw_flen = true;
                if (tag == 42036U) {
                    uint32_t loff = sraw::rd_u32(ep + 8U);
                    assert(loff + 15U <= static_cast<uint32_t>(dgot));
                    assert(std::strcmp(reinterpret_cast<const char *>(dhdr + loff), "FE 20mm F1.8 G") == 0);
                    saw_lens = true;
                }
            }
            assert(saw_fnum && saw_flen && saw_rei && saw_lens);
        }
        size_t gcsv_cnt = 0;
        assert(sraw::export_clip_gyroflow_gcsv(fdg, cg, tmp_gcsv, &gcsv_cnt) && gcsv_cnt == 40U);
        struct stat gst {};
        assert(::stat(tmp_gcsv.c_str(), &gst) == 0 && gst.st_size > 800);
        ::close(fdg);
        ::unlink(tmp_gyro.c_str());
        ::unlink(tmp_gcsv.c_str());

        // Verify unlimited embedded AUD3 + A7S3AUDX audio (both O(1) indexed and power-loss FRM3+AUD3 scan!)
        int fda1 = ::open(tmp_aud_idx.c_str(), O_RDONLY);
        int fda2 = ::open(tmp_aud_trunc.c_str(), O_RDONLY);
        assert(fda1 >= 0 && fda2 >= 0);
        sraw::ClipInfo ca1, ca2;
        assert(sraw::parse_sraw_clip(fda1, tmp_aud_idx, ca1) && ca1.has_embedded_audio() && !ca1.wav.valid);
        assert(sraw::parse_sraw_clip(fda2, tmp_aud_trunc, ca2) && ca2.has_embedded_audio() && !ca2.wav.valid);
        std::vector<float> ach0(2048, 0.0f), ach1(2048, 0.0f);
        float *aptrs[2] = {ach0.data(), ach1.data()};
        assert(sraw::read_clip_audio_planar_f32(fda1, ca1, 100, 2048, aptrs, 2U));
        float apeak = 0.0f;
        for (float v : ach0) apeak = std::max(apeak, std::fabs(v));
        assert(apeak > 0.25f);
        assert(sraw::extract_clip_bwf_wav(fda1, ca1, tmp_ext_wav));
        sraw::WavInfo ext_wi;
        assert(sraw::parse_wav_file(tmp_ext_wav, ext_wi) && ext_wi.total_frames == ca1.effective_audio_frames());
        ::close(fda1);
        ::close(fda2);
        ::unlink(tmp_aud_idx.c_str());
        ::unlink(tmp_aud_trunc.c_str());
        ::unlink(tmp_ext_wav.c_str());

        int fd1 = ::open(tmp_sraw.c_str(), O_RDONLY);
        int fd2 = ::open(tmp_trunc.c_str(), O_RDONLY);
        assert(fd1 >= 0 && fd2 >= 0);

        sraw::ClipInfo c1, c2;
        assert(sraw::parse_sraw_clip(fd1, tmp_sraw, c1));
        assert(sraw::parse_sraw_clip(fd2, tmp_trunc, c2));
        assert(c1.frames.size() == 6 && c1.wav.valid);
        assert(c2.frames.size() == 4 && c2.wav.valid); // FRM3 power-loss scan works!
        ::close(fd1);
        ::close(fd2);
        std::printf("CODEC SELF-TEST PASSED (indexed=%zu frames, powerloss_recovered=%zu frames)\n",
                    c1.frames.size(), c2.frames.size());
        return 0;
    }

    if (argc >= 4 && (std::strcmp(argv[1], "--make-test") == 0 ||
                      std::strcmp(argv[1], "--make-test-lt") == 0 ||
                      std::strcmp(argv[1], "--make-test-lt4") == 0 ||
                      std::strcmp(argv[1], "--make-test-lt5") == 0)) {
        uint32_t rfmt = (std::strcmp(argv[1], "--make-test-lt") == 0) ? 7U
                      : (std::strcmp(argv[1], "--make-test-lt4") == 0) ? 4U
                      : (std::strcmp(argv[1], "--make-test-lt5") == 0) ? 5U : 6U;
        std::string out_path = argv[2];
        uint32_t frames = static_cast<uint32_t>(std::atoi(argv[3]));
        uint32_t w = (argc >= 6) ? static_cast<uint32_t>(std::atoi(argv[4])) : 3840U;
        uint32_t h = (argc >= 6) ? static_cast<uint32_t>(std::atoi(argv[5])) : 2560U;
        if (!generate_test_sraw(out_path, w, h, std::max(1U, frames), true, rfmt)) {
            std::fprintf(stderr, "Failed to generate %s\n", out_path.c_str());
            return 1;
        }
        const char *flbl = (rfmt == 7U) ? "RDC7-LTv3" : (rfmt == 5U) ? "RDC5-LTv2" : (rfmt == 4U) ? "RDC4-LT" : "RDC6-HQ";
        std::printf("Generated 12-bit %s SRAW v3 clip: %s (%ux%u, %u frames + synced 48kHz WAV)\n",
                    flbl, out_path.c_str(), w, h, frames);
        return 0;
    }

    if (argc >= 4 && std::strcmp(argv[1], "--transcode-lt") == 0) {
        int ifd = ::open(argv[2], O_RDONLY);
        if (ifd < 0) { std::perror("open input"); return 1; }
        sraw::ClipInfo ci;
        if (!sraw::parse_sraw_clip(ifd, argv[2], ci) || ci.frames.empty()) {
            std::fprintf(stderr, "Invalid input SRAW clip: %s\n", argv[2]);
            ::close(ifd);
            return 1;
        }
        size_t max_f = (argc >= 5) ? std::min<size_t>(ci.frames.size(), static_cast<size_t>(std::max(1, std::atoi(argv[4])))) : ci.frames.size();
        uint8_t hdr[4096] = {0};
        if (!sraw::pread_exact(ifd, hdr, sizeof(hdr), 0)) { ::close(ifd); return 1; }
        int ofd = ::open(argv[3], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (ofd < 0) { std::perror("open output"); ::close(ifd); return 1; }
        sraw::wr_u64(hdr + 40, max_f);
        sraw::wr_u32(hdr + 48, 7U); // RDC7 SRAW-LT v3
        sraw::wr_u64(hdr + 92, 0ULL);
        sraw::wr_u64(hdr + 128 + 196, 0ULL); // clear index_off & aud_index_off until footer
        if (!write_exact(ofd, hdr, sizeof(hdr))) { ::close(ofd); ::close(ifd); return 1; }

        uint64_t cur_off = 4096ULL, sum_pay = 0ULL;
        std::vector<uint16_t> bayer(static_cast<size_t>(ci.width) * ci.height);
        std::vector<uint8_t> rdc6(static_cast<size_t>(ci.width) * ci.height);
        std::vector<sraw::FrameEntry> out_entries;
        for (size_t f = 0; f < max_f; ++f) {
            const auto &fe = ci.frames[f];
            uint8_t fhdr[64] = {0};
            if (!sraw::pread_exact(ifd, fhdr, 64, fe.file_offset)) break;
            std::vector<uint8_t> in_pay(fe.payload_len);
            if (!sraw::pread_exact(ifd, in_pay.data(), in_pay.size(), fe.file_offset + ci.frame_hdr_size)) break;
            if (ci.raw_fmt == 6U) {
                std::memcpy(rdc6.data(), in_pay.data(), rdc6.size());
            } else {
                if (!sraw::decode_bayer_u16(in_pay.data(), in_pay.size(), ci.width, ci.height, ci.raw_fmt, bayer.data())) break;
                sraw::encode_rdc6_frame(bayer.data(), ci.width, ci.height, rdc6.data());
            }
            std::vector<uint8_t> lt7;
            sraw::transcode_rdc6_to_rdc7_lt(rdc6.data(), ci.width, ci.height, lt7);
            sraw::wr_u32(fhdr + 8, static_cast<uint32_t>(lt7.size()));
            sraw::wr_u16(fhdr + 12, 0U);
            fhdr[14] = 0U;
            if (!write_exact(ofd, fhdr, 64) || !write_exact(ofd, lt7.data(), lt7.size())) break;
            sraw::FrameEntry nfe{};
            nfe.file_offset = cur_off;
            nfe.payload_len = static_cast<uint32_t>(lt7.size());
            nfe.flags = 1U;
            out_entries.push_back(nfe);
            cur_off += 64ULL + lt7.size();
            sum_pay += lt7.size();
        }
        uint64_t idx_off = cur_off;
        std::vector<uint8_t> idx_entries(out_entries.size() * 16U, 0U);
        for (size_t i = 0; i < out_entries.size(); ++i) {
            sraw::wr_u64(idx_entries.data() + i * 16U + 0U, out_entries[i].file_offset);
            sraw::wr_u32(idx_entries.data() + i * 16U + 8U, out_entries[i].payload_len);
            idx_entries[i * 16U + 15U] = 1U;
        }
        uint8_t ihdr[32] = {0};
        std::memcpy(ihdr, "A7S3INDX", 8);
        sraw::wr_u32(ihdr + 8, 2U);
        sraw::wr_u32(ihdr + 12, static_cast<uint32_t>(out_entries.size()));
        sraw::wr_u32(ihdr + 16, 16U);
        sraw::wr_u64(ihdr + 24, sraw::fnv1a_64(idx_entries.data(), idx_entries.size()));
        (void)write_exact(ofd, ihdr, 32);
        (void)write_exact(ofd, idx_entries.data(), idx_entries.size());
        sraw::wr_u64(hdr + 32, out_entries.empty() ? 0ULL : (sum_pay / out_entries.size()));
        sraw::wr_u64(hdr + 40, out_entries.size());
        sraw::wr_u64(hdr + 92, idx_off);
        (void)::pwrite(ofd, hdr, sizeof(hdr), 0);
        ::close(ofd);
        ::close(ifd);
        double avg_mb = out_entries.empty() ? 0.0 : (static_cast<double>(sum_pay) / out_entries.size()) / (1024.0 * 1024.0);
        double fps = static_cast<double>(ci.fps_num) / std::max(1U, ci.fps_den);
        std::printf("Transcoded %zu frames -> RDC7 SRAW-LT v3: %.2f MB/frame (%.1f MB/s @ %.3f fps, %.2f:1 vs 12-bit)\n",
                    out_entries.size(), avg_mb, avg_mb * fps, fps,
                    (static_cast<double>(ci.width) * ci.height * 1.5) / std::max(1.0, static_cast<double>(sum_pay) / std::max<size_t>(1U, out_entries.size())));
        return 0;
    }

    if (argc >= 3 && std::strcmp(argv[1], "--bench") == 0) {
        int fd = ::open(argv[2], O_RDONLY);
        if (fd < 0) { std::perror("open"); return 1; }
        sraw::ClipInfo ci;
        if (!sraw::parse_sraw_clip(fd, argv[2], ci) || ci.frames.empty()) {
            std::fprintf(stderr, "Invalid SRAW v3 clip: %s\n", argv[2]);
            ::close(fd);
            return 1;
        }
        const uint32_t aw = ci.active_w, ah = ci.active_h;
        const bool wb_pre = ((ci.color_hint & 1U) != 0U);
        const sraw::ColorOutputMode cm = ((ci.color_hint & 4U) != 0U) ? sraw::COLOR_SLOG3_SGAMUT3_CINE : sraw::COLOR_REC709_SCENE;
        const size_t page_sz = static_cast<size_t>(::getpagesize());
        const size_t out_bytes = static_cast<size_t>(aw) * ah * 16U;
        const size_t aligned_bytes = (out_bytes + page_sz - 1U) & ~(page_sz - 1U);
        void *out_mem = nullptr;
        if (::posix_memalign(&out_mem, page_sz, aligned_bytes) != 0 || !out_mem) {
            ::close(fd);
            return 1;
        }
        const int iters = (argc >= 4) ? std::max(4, std::atoi(argv[3])) : 16;
        std::vector<uint16_t> bayer(static_cast<size_t>(ci.width) * ci.height);

        // Warmup
        {
            const auto &fe0 = ci.frames[0];
            std::vector<uint8_t> p0(fe0.payload_len);
            (void)sraw::pread_exact(fd, p0.data(), p0.size(), fe0.file_offset + ci.frame_hdr_size);
            (void)sraw::decode_bayer_u16(p0.data(), p0.size(), ci.width, ci.height, ci.raw_fmt, bayer.data());
    #ifdef __APPLE__
        assert(sraw::metal_is_available());
#endif
        if (sraw::metal_is_available()) {
                (void)sraw::metal_decode_and_debayer_to_bgra(
                    fd, fe0.file_offset + ci.frame_hdr_size, fe0.payload_len, nullptr,
                    ci.raw_fmt, 0ULL, ci.width, ci.height, aw, ah,
                    ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                    static_cast<uint8_t *>(out_mem), static_cast<int32_t>(aw * 16U),
                    aw, ah, true, true, wb_pre, nullptr, false, ci.iso);
            }
        }

        // 1. CPU unpack + CPU 32-bit float debayer
        const int cpu_iters = std::min(iters, 6);
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < cpu_iters; ++i) {
            const auto &fe = ci.frames[static_cast<size_t>(i) % ci.frames.size()];
            std::vector<uint8_t> pay(fe.payload_len);
            (void)sraw::pread_exact(fd, pay.data(), pay.size(), fe.file_offset + ci.frame_hdr_size);
            (void)sraw::decode_bayer_u16(pay.data(), pay.size(), ci.width, ci.height, ci.raw_fmt, bayer.data());
            sraw::debayer_to_bgra(
                bayer.data(), ci.width, aw, ah, ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                static_cast<uint8_t *>(out_mem), static_cast<int32_t>(aw * 16U),
                aw, ah, true, true, wb_pre, nullptr, false, ci.iso);
        }
        double cpu_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / cpu_iters;

        // 2. Old hybrid (CPU unpack + Metal debayer with 192 MB unaligned memcpy simulated via +64B offset)
        void *unaligned_mem = nullptr;
        (void)::posix_memalign(&unaligned_mem, page_sz, aligned_bytes + page_sz);
        uint8_t *unaligned_ptr = static_cast<uint8_t *>(unaligned_mem) + 64U;
        double old_hybrid_ms = 0.0, gpu_cold_ms = 0.0, gpu_cached_ms = 0.0;
#ifdef __APPLE__
        assert(sraw::metal_is_available());
#endif
        if (sraw::metal_is_available()) {
            const int hyb_iters = std::min(iters, 8);
            auto th0 = std::chrono::steady_clock::now();
            for (int i = 0; i < hyb_iters; ++i) {
                const auto &fe = ci.frames[static_cast<size_t>(i) % ci.frames.size()];
                std::vector<uint8_t> pay(fe.payload_len);
                (void)sraw::pread_exact(fd, pay.data(), pay.size(), fe.file_offset + ci.frame_hdr_size);
                (void)sraw::decode_bayer_u16(pay.data(), pay.size(), ci.width, ci.height, ci.raw_fmt, bayer.data());
                (void)sraw::metal_debayer_to_bgra(
                    bayer.data(), ci.width, aw, ah, ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                    unaligned_ptr, static_cast<int32_t>(aw * 16U),
                    aw, ah, true, true, wb_pre, nullptr, false, ci.iso);
            }
            old_hybrid_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - th0).count() / hyb_iters;

            // 3. New v1.4.0 Full Metal GPU Unpack + Zero-Copy 32-bit float Debayer (cold playback, cache_key=0)
            auto tg0 = std::chrono::steady_clock::now();
            for (int i = 0; i < iters; ++i) {
                const auto &fe = ci.frames[static_cast<size_t>(i) % ci.frames.size()];
                (void)sraw::metal_decode_and_debayer_to_bgra(
                    fd, fe.file_offset + ci.frame_hdr_size, fe.payload_len, nullptr,
                    ci.raw_fmt, 0ULL /* cold */, ci.width, ci.height, aw, ah,
                    ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                    static_cast<uint8_t *>(out_mem), static_cast<int32_t>(aw * 16U),
                    aw, ah, true, true, wb_pre, nullptr, false, ci.iso);
            }
            gpu_cold_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tg0).count() / iters;

            // 4. New v1.4.0 Cached 8-Frame GPU LRU Live Grading (ISO/WB/EV slider scrub, 0 disk I/O + 0 unpack + zero-copy)
            uint64_t live_key = sraw::make_bayer_cache_key(argv[2], ci.file_size, 1, 0U);
            const auto &fe0 = ci.frames[0];
            sraw::RawDecodeSettings st{};
            sraw::init_default_raw_settings(st, ci.wb_kelvin);
            (void)sraw::metal_decode_and_debayer_to_bgra(
                fd, fe0.file_offset + ci.frame_hdr_size, fe0.payload_len, nullptr,
                ci.raw_fmt, live_key, ci.width, ci.height, aw, ah,
                ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                static_cast<uint8_t *>(out_mem), static_cast<int32_t>(aw * 16U),
                aw, ah, true, true, wb_pre, &st, false, ci.iso);

            auto tc0 = std::chrono::steady_clock::now();
            for (int i = 0; i < iters; ++i) {
                st.exposure_ev = -1.0f + 0.1f * static_cast<float>(i);
                (void)sraw::metal_decode_and_debayer_to_bgra(
                    -1, 0ULL, 0U, nullptr,
                    ci.raw_fmt, live_key, ci.width, ci.height, aw, ah,
                    ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                    static_cast<uint8_t *>(out_mem), static_cast<int32_t>(aw * 16U),
                    aw, ah, true, true, wb_pre, &st, false, ci.iso);
            }
            gpu_cached_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc0).count() / iters;

            // 5. v1.5.1 Premiere Real-Time Playback (Prefetched GPU Bayer Cache + BGRA_4444_8u pooled PPix output)
            for (int i = 0; i < std::min<int>(8, static_cast<int>(ci.frames.size())); ++i) {
                const auto &pffe = ci.frames[static_cast<size_t>(i)];
                uint64_t pk = sraw::make_bayer_cache_key(argv[2], ci.file_size, 99, static_cast<uint32_t>(i));
                (void)sraw::metal_prefetch_bayer_to_cache(
                    fd, pffe.file_offset + ci.frame_hdr_size, pffe.payload_len, ci.raw_fmt, pk, ci.width, ci.height);
            }
            double play_8u_ms = 0.0;
            {
                const size_t n_pf = std::min<size_t>(8U, ci.frames.size());
                auto tp0 = std::chrono::steady_clock::now();
                for (int i = 0; i < iters; ++i) {
                    uint32_t fi = static_cast<uint32_t>(static_cast<size_t>(i) % n_pf);
                    uint64_t pk = sraw::make_bayer_cache_key(argv[2], ci.file_size, 99, fi);
                    (void)sraw::metal_decode_and_debayer_to_bgra(
                        -1, 0ULL, 0U, nullptr,
                        ci.raw_fmt, pk, ci.width, ci.height, aw, ah,
                        ci.black_level, ci.white_level, ci.wb_kelvin, cm,
                        unaligned_ptr, static_cast<int32_t>(aw * 4U),
                        aw, ah, false /* BGRA_4444_8u */, true, wb_pre, &st, false, ci.iso);
                }
                play_8u_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp0).count() / iters;
            }
            std::free(unaligned_mem);
            std::free(out_mem);
            ::close(fd);

            const char *fstr = (ci.raw_fmt == 4U) ? "RDC4-LT" : (ci.raw_fmt == 5U) ? "RDC5-LTv2" : (ci.raw_fmt == 6U) ? "RDC6-HQ" : (ci.raw_fmt == 7U) ? "RDC7-LTv3" : "RAW16";
            double avg_mb = 0.0;
            for (const auto &fe : ci.frames) avg_mb += fe.payload_len;
            avg_mb = (avg_mb / std::max<size_t>(1U, ci.frames.size())) / (1024.0 * 1024.0);
            std::printf("BENCH %s (%ux%u %s, %.2f MB/frame):\n"
                        "  CPU Full (unpack + debayer 32f)          : %7.2f ms/frame (%6.1f fps)\n"
                        "  v1.3 Hybrid (CPU unpack + Metal 32f)     : %7.2f ms/frame (%6.1f fps)\n"
                        "  v1.4 Metal Cold (GPU unpack + ZC 32f)    : %7.2f ms/frame (%6.1f fps)  [%.2fx vs v1.3]\n"
                        "  v1.5.1 Premiere Playback (Prefetch + 8u) : %7.2f ms/frame (%6.1f fps)  [%.2fx vs v1.3]\n"
                        "  v1.5.1 Metal Live Grade (12f LRU ZC 32f) : %7.2f ms/frame (%6.1f fps)  [%.2fx vs v1.3]\n",
                        argv[2], aw, ah, fstr, avg_mb,
                        cpu_ms, 1000.0 / std::max(0.01, cpu_ms),
                        old_hybrid_ms, 1000.0 / std::max(0.01, old_hybrid_ms),
                        gpu_cold_ms, 1000.0 / std::max(0.01, gpu_cold_ms),
                        old_hybrid_ms / std::max(0.01, gpu_cold_ms),
                        play_8u_ms, 1000.0 / std::max(0.01, play_8u_ms),
                        old_hybrid_ms / std::max(0.01, play_8u_ms),
                        gpu_cached_ms, 1000.0 / std::max(0.01, gpu_cached_ms),
                        old_hybrid_ms / std::max(0.01, gpu_cached_ms));
            return 0;
        }
        std::free(unaligned_mem);
        std::free(out_mem);
        ::close(fd);
        return 0;
    }

    if (argc >= 4 && std::strcmp(argv[1], "--test-plugin") == 0) {
        return run_plugin_abi_test(argv[2], argv[3]);
    }

    if (argc >= 3 && std::strcmp(argv[1], "--verify-clip") == 0) {
        return run_clip_qc_verification(argv[2]);
    }

    if (argc >= 3 && std::strcmp(argv[1], "--info") == 0) {
        int fd = ::open(argv[2], O_RDONLY);
        if (fd < 0) { std::perror("open"); return 1; }
        sraw::ClipInfo info;
        if (!sraw::parse_sraw_clip(fd, argv[2], info)) {
            std::fprintf(stderr, "Invalid SRAW v3 file: %s\n", argv[2]);
            ::close(fd);
            return 1;
        }
        char tc[18];
        sraw::format_smpte_timecode(info.tc_packed, info.fps_num, info.fps_den, tc);
        const char *fstr = (info.raw_fmt == 4U) ? "RDC4-LT"
                         : (info.raw_fmt == 5U) ? "RDC5-LTv2"
                         : (info.raw_fmt == 6U) ? "RDC6-HQ"
                         : (info.raw_fmt == 7U) ? "RDC7-LTv3" : "RAW16";
        std::string aud_desc = "none";
        if (info.has_embedded_audio()) {
            char abuf[128];
            std::snprintf(abuf, sizeof(abuf), "embedded AUD3 (%u Hz %uch, %.2fs)%s",
                          info.effective_audio_sr(),
                          info.effective_audio_channels(),
                          static_cast<double>(info.effective_audio_frames()) / std::max(1U, info.effective_audio_sr()),
                          info.wav.valid ? " + companion WAV" : "");
            aud_desc = abuf;
        } else if (info.wav.valid) {
            aud_desc = info.wav.path;
        } else if (info.mp4_aud.valid) {
            char mbuf[256];
            std::snprintf(mbuf, sizeof(mbuf), "companion MP4 LPCM (%s, %u Hz %uch, %.2fs)",
                          info.mp4_aud.path.c_str(),
                          info.mp4_aud.sample_rate,
                          info.mp4_aud.channels,
                          static_cast<double>(info.mp4_aud.total_frames) / std::max(1U, info.mp4_aud.sample_rate));
            aud_desc = mbuf;
        }
        std::string sh_desc;
        {
            char sbuf[64];
            if (info.shutter_angle_mdeg >= 1000U) {
                std::snprintf(sbuf, sizeof(sbuf), "%u/%us (%.1f deg)",
                              info.shutter_num, info.shutter_den, info.shutter_angle_mdeg / 1000.0);
            } else {
                std::snprintf(sbuf, sizeof(sbuf), "%u/%us", info.shutter_num, info.shutter_den);
            }
            sh_desc = sbuf;
        }
        std::string gamma_str = info.friendly_gamma_label();
        std::string prim_str  = info.friendly_primaries_label();
        std::string iso_desc;
        {
            char ibuf[96];
            if (info.exposure_index >= 40U && info.exposure_index != info.iso) {
                std::snprintf(ibuf, sizeof(ibuf), "%u (Base %u / %u EI)", info.iso, info.effective_base_iso(), info.exposure_index);
            } else if (info.base_iso >= 40U && info.base_iso != info.iso) {
                std::snprintf(ibuf, sizeof(ibuf), "%u (Base %u)", info.iso, info.base_iso);
            } else {
                std::snprintf(ibuf, sizeof(ibuf), "%u", info.iso);
            }
            iso_desc = ibuf;
        }
        std::string lens_desc;
        if (info.lens_model[0] != '\0' || info.f_number_x100 > 0U || info.focal_length_x100 > 0U) {
            char lbuf[192];
            int pos = 0;
            pos += std::snprintf(lbuf + pos, sizeof(lbuf) - static_cast<size_t>(pos), " | Lens: %s",
                                 info.lens_model[0] ? info.lens_model : "Manual/E-Mount");
            if (info.focal_length_x100 > 0U) {
                pos += std::snprintf(lbuf + pos, sizeof(lbuf) - static_cast<size_t>(pos), " %.1fmm",
                                     info.focal_length_x100 / 100.0);
            }
            if (info.f_number_x100 > 0U) {
                pos += std::snprintf(lbuf + pos, sizeof(lbuf) - static_cast<size_t>(pos), " f/%.2g",
                                     info.f_number_x100 / 100.0);
            }
            if (info.focus_distance_mm > 0U) {
                pos += std::snprintf(lbuf + pos, sizeof(lbuf) - static_cast<size_t>(pos), " (Focus %.2fm)",
                                     info.focus_distance_mm / 1000.0);
            }
            if (info.ibis_mode <= 2U) {
                pos += std::snprintf(lbuf + pos, sizeof(lbuf) - static_cast<size_t>(pos), " [%s]",
                                     info.ibis_mode_label());
            }
            lens_desc = lbuf;
        }
        std::printf("Magic: %s (v%u) | Res: %ux%u (active %ux%u) | Format: %s (%u-bit, %s / %s) | Frames: %zu @ %.3f fps | TC: %s | ISO: %s | Shutter: %s | WB: %uK (%s)%s | Gyro: %llu samples | Audio: %s\n",
                    info.magic, info.version, info.width, info.height, info.active_w, info.active_h,
                    fstr, info.bit_depth, gamma_str.c_str(), prim_str.c_str(),
                    info.frames.size(), static_cast<double>(info.fps_num) / info.fps_den,
                    tc, iso_desc.c_str(), sh_desc.c_str(), info.wb_kelvin, info.wb_mode_label(),
                    lens_desc.c_str(),
                    static_cast<unsigned long long>(info.total_gyro_samples),
                    aud_desc.c_str());
        ::close(fd);
        return 0;
    }

    if (argc >= 4 && std::strcmp(argv[1], "--export-gcsv") == 0) {
        int fd = ::open(argv[2], O_RDONLY);
        if (fd < 0) { std::perror("open"); return 1; }
        sraw::ClipInfo info;
        if (!sraw::parse_sraw_clip(fd, argv[2], info) || info.frames.empty()) {
            std::fprintf(stderr, "Invalid or empty SRAW v3 file: %s\n", argv[2]);
            ::close(fd);
            return 1;
        }
        size_t written = 0;
        bool ok = sraw::export_clip_gyroflow_gcsv(fd, info, argv[3], &written);
        ::close(fd);
        if (!ok) {
            std::fprintf(stderr, "Failed writing Gyroflow .gcsv: %s\n", argv[3]);
            return 1;
        }
        std::printf("Exported Gyroflow v1.3 IMU log (%zu samples, readout=%.2f ms) -> %s\n",
                    written,
                    (info.active_h * 16U > info.active_w * 10U) ? 8.70 : 8.50,
                    argv[3]);
        return 0;
    }

    if (argc >= 4 && std::strcmp(argv[1], "--extract-wav") == 0) {
        int fd = ::open(argv[2], O_RDONLY);
        if (fd < 0) { std::perror("open"); return 1; }
        sraw::ClipInfo info;
        if (!sraw::parse_sraw_clip(fd, argv[2], info) || !info.has_any_audio()) {
            std::fprintf(stderr, "No embedded AUD3 or companion WAV audio found in: %s\n", argv[2]);
            ::close(fd);
            return 1;
        }
        bool ok = sraw::extract_clip_bwf_wav(fd, info, argv[3]);
        ::close(fd);
        if (!ok) {
            std::fprintf(stderr, "Failed writing BWF WAV: %s\n", argv[3]);
            return 1;
        }
        std::printf("Extracted synced %u Hz %u-ch BWF WAV (%.3fs) -> %s\n",
                    info.effective_audio_sr(),
                    info.effective_audio_channels(),
                    static_cast<double>(info.effective_audio_frames()) / std::max(1U, info.effective_audio_sr()),
                    argv[3]);
        return 0;
    }

    if (argc >= 4 && std::strcmp(argv[1], "--export-dng") == 0) {
        std::string sraw_path = argv[2];
        std::string out_dir   = argv[3];
        int fd = ::open(sraw_path.c_str(), O_RDONLY);
        if (fd < 0) { std::perror("open"); return 1; }
        sraw::ClipInfo info;
        if (!sraw::parse_sraw_clip(fd, sraw_path, info) || info.frames.empty()) {
            std::fprintf(stderr, "Invalid or empty SRAW v3 file: %s\n", sraw_path.c_str());
            ::close(fd);
            return 1;
        }
        ::mkdir(out_dir.c_str(), 0755);

        std::string stem = sraw_path;
        auto slash = stem.find_last_of("/\\");
        if (slash != std::string::npos) stem = stem.substr(slash + 1);
        auto dot = stem.find_last_of('.');
        if (dot != std::string::npos) stem = stem.substr(0, dot);

        size_t start_f = (argc >= 5) ? static_cast<size_t>(std::max(0, std::atoi(argv[4]))) : 0U;
        if (start_f >= info.frames.size()) start_f = 0U;
        size_t max_cnt = info.frames.size() - start_f;
        size_t count_f = (argc >= 6) ? std::min<size_t>(max_cnt, static_cast<size_t>(std::max(1, std::atoi(argv[5])))) : max_cnt;

        std::atomic<size_t> failed{0};
        auto export_one = [&](size_t idx) {
            size_t f = start_f + idx;
            const auto &fe = info.frames[f];
            std::vector<uint8_t> raw_buf(fe.payload_len);
            if (!sraw::pread_exact(fd, raw_buf.data(), fe.payload_len, fe.file_offset + info.frame_hdr_size)) {
                ++failed;
                return;
            }
            std::vector<uint16_t> bayer(static_cast<size_t>(info.width) * info.height);
            if (!sraw::decode_bayer_u16(raw_buf.data(), raw_buf.size(), info.width, info.height, info.raw_fmt, bayer.data())) {
                ++failed;
                return;
            }
            char dng_name[128];
            std::snprintf(dng_name, sizeof(dng_name), "/%s_%06zu.dng", stem.c_str(), f);
            if (!sraw::write_cinemadng_frame(bayer.data(), info.width, info, static_cast<uint32_t>(f), nullptr, out_dir + dng_name)) {
                ++failed;
            }
        };

#ifdef __APPLE__
        dispatch_apply(count_f, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t idx) {
            export_one(idx);
        });
#else
        for (size_t idx = 0; idx < count_f; ++idx) export_one(idx);
#endif

        bool wav_exported = false;
        std::string wav_out = out_dir + "/" + stem + ".wav";
        if (info.has_any_audio() && start_f == 0U && count_f == info.frames.size()) {
            wav_exported = sraw::extract_clip_bwf_wav(fd, info, wav_out);
        }
        ::close(fd);
        if (failed.load() > 0) {
            std::fprintf(stderr, "CinemaDNG export failed on %zu/%zu frames\n", failed.load(), count_f);
            return 1;
        }
        std::printf("Exported %zu lossless CinemaDNG 1.4 frames (%ux%u RGGB)%s -> %s\n",
                    count_f, info.active_w, info.active_h,
                    wav_exported ? " + synced BWF .wav" : "",
                    out_dir.c_str());
        return 0;
    }

    if (argc >= 5 && std::strcmp(argv[1], "--export-ppm") == 0) {
        int fd = ::open(argv[2], O_RDONLY);
        if (fd < 0) { std::perror("open"); return 1; }
        sraw::ClipInfo info;
        if (!sraw::parse_sraw_clip(fd, argv[2], info) || info.frames.empty()) {
            std::fprintf(stderr, "Invalid or empty SRAW v3 file: %s\n", argv[2]);
            ::close(fd);
            return 1;
        }
        size_t fidx = static_cast<size_t>(std::atoi(argv[3]));
        if (fidx >= info.frames.size()) fidx = info.frames.size() - 1;
        const auto &fe = info.frames[fidx];
        std::vector<uint8_t> raw_buf(fe.payload_len);
        if (!sraw::pread_exact(fd, raw_buf.data(), fe.payload_len, fe.file_offset + info.frame_hdr_size)) {
            std::fprintf(stderr, "Failed reading frame %zu\n", fidx);
            ::close(fd);
            return 1;
        }
        ::close(fd);

        uint32_t out_w = info.active_w ? info.active_w : info.width;
        uint32_t out_h = info.active_h ? info.active_h : info.height;
        std::vector<uint16_t> bayer(static_cast<size_t>(info.width) * info.height);
        if (!sraw::decode_bayer_u16(raw_buf.data(), raw_buf.size(), info.width, info.height, info.raw_fmt, bayer.data())) {
            std::fprintf(stderr, "Failed decoding Bayer payload\n");
            return 1;
        }
        std::vector<uint8_t> bgra(static_cast<size_t>(out_w) * out_h * 4U);
        bool wb_pre = ((info.color_hint & 1U) != 0U);
        sraw::debayer_to_bgra(
            bayer.data(),
            info.width,
            out_w,
            out_h,
            info.black_level,
            info.white_level,
            info.wb_kelvin,
            sraw::COLOR_REC709_SCENE,
            bgra.data(),
            static_cast<int32_t>(out_w * 4U),
            out_w,
            out_h,
            false /* 8u */,
            false /* top-down */,
            wb_pre,
            nullptr,
            false,
            info.iso);

        FILE *fp = std::fopen(argv[4], "wb");
        if (!fp) { std::perror("fopen"); return 1; }
        std::fprintf(fp, "P6\n%u %u\n255\n", out_w, out_h);
        std::vector<uint8_t> rgb_row(static_cast<size_t>(out_w) * 3U);
        for (uint32_t y = 0; y < out_h; ++y) {
            const uint8_t *sr = bgra.data() + static_cast<size_t>(y) * out_w * 4U;
            for (uint32_t x = 0; x < out_w; ++x) {
                rgb_row[x * 3 + 0] = sr[x * 4 + 2];
                rgb_row[x * 3 + 1] = sr[x * 4 + 1];
                rgb_row[x * 3 + 2] = sr[x * 4 + 0];
            }
            std::fwrite(rgb_row.data(), 1, rgb_row.size(), fp);
        }
        std::fclose(fp);
        std::printf("Exported frame %zu/%zu (%ux%u Rec.709 preview, wb_pre=%d) -> %s\n",
                    fidx, info.frames.size(), out_w, out_h, wb_pre ? 1 : 0, argv[4]);
        return 0;
    }

    std::fprintf(stderr,
                 "Usage:\n"
                 "  sraw_tool --self-test\n"
                 "  sraw_tool --make-test[-lt|-lt4|-lt5] <out.sraw> <frames> [width height]\n"
                 "  sraw_tool --info <clip.sraw>\n"
                 "  sraw_tool --verify-clip <clip.sraw>\n"
                 "  sraw_tool --bench <clip.sraw> [iters]\n"
                 "  sraw_tool --export-ppm <clip.sraw> <frame_idx> <out.ppm>\n"
                 "  sraw_tool --export-dng <clip.sraw> <out_dir> [start_frame count]\n"
                 "  sraw_tool --extract-wav <clip.sraw> <out.wav>\n"
                 "  sraw_tool --export-gcsv <clip.sraw> <out.gcsv>\n"
                 "  sraw_tool --test-plugin <SRAWImporter binary> <clip.sraw>\n");
    return 1;
}
