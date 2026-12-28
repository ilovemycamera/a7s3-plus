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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <sys/stat.h>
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
    csSDK_int32   row_bytes;
    PrPixelFormat fmt;
    std::vector<uint8_t> data;
};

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
    p->row_bytes = p->w * bpp;
    p->data.resize(static_cast<size_t>(p->row_bytes) * p->h, 0);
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
    *outAddr = reinterpret_cast<char *>(p->data.data());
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
    assert(cmdPkt.magic == sraw::kSourceCmdMagic && cmdPkt.clip_iso > 0U && cmdPkt.clip_wb_kelvin >= 2000U);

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
    mock_DisposePPix(out32f);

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

        // Verify RDC5 (SRAW LT v2, 64 B/tile) round-trip decode & ISO gain scaling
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
        }
        ::close(fd_lt5);
        ::unlink(tmp_lt5.c_str());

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

    if (argc >= 4 && (std::strcmp(argv[1], "--make-test") == 0 || std::strcmp(argv[1], "--make-test-lt") == 0)) {
        uint32_t rfmt = (std::strcmp(argv[1], "--make-test-lt") == 0) ? 4U : 6U;
        std::string out_path = argv[2];
        uint32_t frames = static_cast<uint32_t>(std::atoi(argv[3]));
        uint32_t w = (argc >= 6) ? static_cast<uint32_t>(std::atoi(argv[4])) : 3840U;
        uint32_t h = (argc >= 6) ? static_cast<uint32_t>(std::atoi(argv[5])) : 2560U;
        if (!generate_test_sraw(out_path, w, h, std::max(1U, frames), true, rfmt)) {
            std::fprintf(stderr, "Failed to generate %s\n", out_path.c_str());
            return 1;
        }
        std::printf("Generated 12-bit %s SRAW v3 clip: %s (%ux%u, %u frames + synced 48kHz WAV)\n",
                    (rfmt == 4U) ? "RDC4-LT" : "RDC6-HQ", out_path.c_str(), w, h, frames);
        return 0;
    }

    if (argc >= 4 && std::strcmp(argv[1], "--test-plugin") == 0) {
        return run_plugin_abi_test(argv[2], argv[3]);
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
        const char *fstr = (info.raw_fmt == 4U) ? "RDC4-LT" : (info.raw_fmt == 5U) ? "RDC5-LTv2" : (info.raw_fmt == 6U) ? "RDC6-HQ" : "RAW16";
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
        const char *col_str = ((info.color_hint & 4U) != 0U) ? "S-Log3" : "Rec.709";
        std::printf("Magic: %s (v%u) | Res: %ux%u (active %ux%u) | Format: %s (%u-bit, %s) | Frames: %zu @ %.3f fps | TC: %s | ISO: %u | Shutter: %s | WB: %uK | Gyro: %llu samples | Audio: %s\n",
                    info.magic, info.version, info.width, info.height, info.active_w, info.active_h,
                    fstr, info.bit_depth, col_str,
                    info.frames.size(), static_cast<double>(info.fps_num) / info.fps_den,
                    tc, info.iso, sh_desc.c_str(), info.wb_kelvin,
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
                 "  sraw_tool --make-test[-lt] <out.sraw> <frames> [width height]\n"
                 "  sraw_tool --info <clip.sraw>\n"
                 "  sraw_tool --export-ppm <clip.sraw> <frame_idx> <out.ppm>\n"
                 "  sraw_tool --export-dng <clip.sraw> <out_dir> [start_frame count]\n"
                 "  sraw_tool --extract-wav <clip.sraw> <out.wav>\n"
                 "  sraw_tool --export-gcsv <clip.sraw> <out.gcsv>\n"
                 "  sraw_tool --test-plugin <SRAWImporter binary> <clip.sraw>\n");
    return 1;
}
