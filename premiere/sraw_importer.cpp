/*
 * SRAWImporter — Native Adobe Premiere Pro C++ Importer for Sony BIONZ XR 12-bit .SRAW (SRAW v3)
 *
 * Features:
 *   - Direct timeline import & playback of .SRAW (12-bit RDC4 SRAW-LT, RDC6 SRAW-HQ, & 16-bit RAW16)
 *   - Native macOS "Source Settings..." panel (Color Space: S-Log3/S-Gamut3.Cine, Rec.709, Linear;
 *     Exposure +-6 EV; White Balance Kelvin & Tint; Highlight Recovery; Metal GPU toggle)
 *   - Apple Metal GPU Compute demosaicing + color science (with multi-core CPU GCD fallback)
 *   - 32-bit floating-point pipeline (PrPixelFormat_BGRA_4444_32f, PrPixelFormat_BGRA_4444_32f_Linear, BGRA_4444_8u)
 *   - Fast 1/2 & 1/4 proxy resolution decoding for smooth scrubbing on 4K / 4.2K / 7K RAW timelines
 *   - Unlimited embedded AUD3 48 kHz Stereo PCM audio + companion Broadcast .WAV audio import
 *   - SMPTE ST 12-3 BCD Timecode, Reel Name, and power-loss FRM3 + AUD3 stream recovery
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

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#endif

static constexpr csSDK_uint32 kSrawFileType = 'SRAW';
static constexpr csSDK_int32  kSrawPipelineCacheSalt = 0x1501;

extern "C" DllExport PREMPLUGENTRY xImportEntry(
    csSDK_int32 selector,
    imStdParms *stdParms,
    void *param1,
    void *param2);

namespace {

static size_t utf16_len(const prUTF16Char *s) {
    if (!s) return 0;
    size_t n = 0;
    while (s[n] != 0) ++n;
    return n;
}

static std::string utf16_to_utf8(const prUTF16Char *u16) {
    if (!u16) return {};
    size_t n = utf16_len(u16);
    if (n == 0) return {};
#ifdef __APPLE__
    CFStringRef cf = CFStringCreateWithCharacters(kCFAllocatorDefault, reinterpret_cast<const UniChar *>(u16), static_cast<CFIndex>(n));
    if (!cf) return {};
    CFIndex max_bytes = CFStringGetMaximumSizeForEncoding(n, kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<size_t>(max_bytes), '\0');
    Boolean ok = CFStringGetCString(cf, out.data(), max_bytes, kCFStringEncodingUTF8);
    CFRelease(cf);
    if (!ok) return {};
    out.resize(std::strlen(out.c_str()));
    return out;
#else
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        uint32_t cp = u16[i];
        if (cp < 0x80U) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800U) {
            out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        }
    }
    return out;
#endif
}

static std::string basename_utf8(const std::string &path) {
    auto slash = path.find_last_of("/\\");
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

static void copy_ascii_to_utf16(const char *ascii, prUTF16Char *dst, size_t max_chars) {
    if (!dst || max_chars == 0) return;
    size_t i = 0;
    if (ascii) {
        for (; ascii[i] != '\0' && i + 1 < max_chars; ++i) {
            dst[i] = static_cast<prUTF16Char>(static_cast<unsigned char>(ascii[i]));
        }
    }
    dst[i] = 0;
}

static bool has_sraw_extension(const std::string &path) {
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot + 1);
    for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return (ext == "sraw");
}

static sraw::ColorOutputMode detect_color_mode(const std::string &path, const sraw::ClipInfo &clip) {
    if ((clip.color_hint & 4U) != 0U) return sraw::COLOR_SLOG3_SGAMUT3_CINE;
    std::string lower = path;
    for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower.find("slog3") != std::string::npos) {
        return sraw::COLOR_SLOG3_SGAMUT3_CINE;
    }
    std::string sidecar = path + ".slog3";
    if (::access(sidecar.c_str(), F_OK) == 0) {
        return sraw::COLOR_SLOG3_SGAMUT3_CINE;
    }
    return sraw::COLOR_REC709_SCENE;
}

struct SharedFd {
    int fd = -1;
    explicit SharedFd(int f) : fd(f) {}
    ~SharedFd() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    SharedFd(const SharedFd &) = delete;
    SharedFd &operator=(const SharedFd &) = delete;
};

#ifdef __APPLE__
static std::atomic<int> g_prefetch_inflight{0};

static dispatch_queue_t sraw_prefetch_queue() {
    static dispatch_queue_t q = dispatch_queue_create("org.a7s3plus.sraw.prefetch", DISPATCH_QUEUE_SERIAL);
    return q;
}
#endif

struct SrawPrivateState {
    std::string               path;
    std::shared_ptr<SharedFd> sfd;
    std::shared_ptr<SharedFd> companion_aud_sfd;
    int64_t                   mtime_sec = 0;
    sraw::ClipInfo            clip;
    sraw::ColorOutputMode     color_mode = sraw::COLOR_REC709_SCENE;
    csSDK_int32               importer_id = 0;
    PrAudioSample             audio_pos = 0;
    std::atomic<int64_t>      last_video_frame{-2};
    std::mutex                io_mu;

    SPBasicSuite          *basic_suite = nullptr;
    PrSDKPPixCreatorSuite *ppix_creator = nullptr;
    PrSDKPPixCacheSuite   *ppix_cache = nullptr;
    PrSDKPPixSuite        *ppix_suite = nullptr;
    PrSDKTimeSuite        *time_suite = nullptr;

    ~SrawPrivateState() {
        close_fd();
        release_suites();
    }

    // Caller holds io_mu
    int ensure_fd_locked() {
        if (sfd && sfd->fd >= 0) return sfd->fd;
        if (path.empty()) return -1;
        int nfd = ::open(path.c_str(), O_RDONLY);
        if (nfd < 0) return -1;
        sfd = std::make_shared<SharedFd>(nfd);
        return nfd;
    }

    std::shared_ptr<SharedFd> acquire_shared_fd() {
        std::lock_guard<std::mutex> lk(io_mu);
        if (ensure_fd_locked() < 0) return nullptr;
        return sfd;
    }

    std::shared_ptr<SharedFd> acquire_companion_audio_fd() {
        std::lock_guard<std::mutex> lk(io_mu);
        if (companion_aud_sfd && companion_aud_sfd->fd >= 0) return companion_aud_sfd;
        const std::string &apath = clip.wav.valid ? clip.wav.path : (clip.mp4_aud.valid ? clip.mp4_aud.path : std::string{});
        if (apath.empty()) return nullptr;
        int afd = ::open(apath.c_str(), O_RDONLY);
        if (afd < 0) return nullptr;
        companion_aud_sfd = std::make_shared<SharedFd>(afd);
        return companion_aud_sfd;
    }

    void close_fd() {
        sfd.reset();
        companion_aud_sfd.reset();
    }

    void acquire_suites(imStdParms *stdParms) {
        if (!stdParms || !stdParms->piSuites || !stdParms->piSuites->utilFuncs) return;
        if (!basic_suite) {
            basic_suite = stdParms->piSuites->utilFuncs->getSPBasicSuite();
        }
        if (!basic_suite) return;
        if (!ppix_creator) {
            const void *s = nullptr;
            if (basic_suite->AcquireSuite(kPrSDKPPixCreatorSuite, kPrSDKPPixCreatorSuiteVersion, &s) == kSPNoError) {
                ppix_creator = reinterpret_cast<PrSDKPPixCreatorSuite *>(const_cast<void *>(s));
            }
        }
        if (!ppix_cache) {
            const void *s = nullptr;
            if (basic_suite->AcquireSuite(kPrSDKPPixCacheSuite, kPrSDKPPixCacheSuiteVersion, &s) == kSPNoError) {
                ppix_cache = reinterpret_cast<PrSDKPPixCacheSuite *>(const_cast<void *>(s));
            }
        }
        if (!ppix_suite) {
            const void *s = nullptr;
            if (basic_suite->AcquireSuite(kPrSDKPPixSuite, kPrSDKPPixSuiteVersion, &s) == kSPNoError) {
                ppix_suite = reinterpret_cast<PrSDKPPixSuite *>(const_cast<void *>(s));
            }
        }
        if (!time_suite) {
            const void *s = nullptr;
            if (basic_suite->AcquireSuite(kPrSDKTimeSuite, kPrSDKTimeSuiteVersion, &s) == kSPNoError) {
                time_suite = reinterpret_cast<PrSDKTimeSuite *>(const_cast<void *>(s));
            }
        }
    }

    void release_suites() {
        if (!basic_suite) return;
        if (ppix_creator) {
            basic_suite->ReleaseSuite(kPrSDKPPixCreatorSuite, kPrSDKPPixCreatorSuiteVersion);
            ppix_creator = nullptr;
        }
        if (ppix_cache) {
            basic_suite->ReleaseSuite(kPrSDKPPixCacheSuite, kPrSDKPPixCacheSuiteVersion);
            ppix_cache = nullptr;
        }
        if (ppix_suite) {
            basic_suite->ReleaseSuite(kPrSDKPPixSuite, kPrSDKPPixSuiteVersion);
            ppix_suite = nullptr;
        }
        if (time_suite) {
            basic_suite->ReleaseSuite(kPrSDKTimeSuite, kPrSDKTimeSuiteVersion);
            time_suite = nullptr;
        }
        basic_suite = nullptr;
    }
};

struct SrawHandleBox {
    SrawPrivateState *state;
};

static SrawPrivateState *get_or_create_state(imStdParms *stdParms, void **io_priv) {
    if (!io_priv) return nullptr;
    if (*io_priv) {
        auto **boxH = reinterpret_cast<SrawHandleBox **>(*io_priv);
        if (boxH && *boxH) return (*boxH)->state;
    }
    if (!stdParms || !stdParms->piSuites || !stdParms->piSuites->memFuncs) return nullptr;
    char **rawH = stdParms->piSuites->memFuncs->newHandle(sizeof(SrawHandleBox));
    if (!rawH || !*rawH) return nullptr;
    auto **boxH = reinterpret_cast<SrawHandleBox **>(rawH);
    (*boxH)->state = new (std::nothrow) SrawPrivateState();
    if (!(*boxH)->state) {
        stdParms->piSuites->memFuncs->disposeHandle(rawH);
        return nullptr;
    }
    *io_priv = reinterpret_cast<void *>(boxH);
    return (*boxH)->state;
}

static SrawPrivateState *unwrap_state(void *priv) {
    if (!priv) return nullptr;
    auto **boxH = reinterpret_cast<SrawHandleBox **>(priv);
    return (boxH && *boxH) ? (*boxH)->state : nullptr;
}

static void destroy_state(imStdParms *stdParms, void *priv) {
    if (!priv) return;
    auto **boxH = reinterpret_cast<SrawHandleBox **>(priv);
    if (boxH && *boxH && (*boxH)->state) {
        delete (*boxH)->state;
        (*boxH)->state = nullptr;
    }
    if (stdParms && stdParms->piSuites && stdParms->piSuites->memFuncs) {
        stdParms->piSuites->memFuncs->disposeHandle(reinterpret_cast<char **>(priv));
    }
}

static prMALError on_init(imStdParms *stdParms, imImportInfoRec *info) {
    if (!info) return imOtherErr;
    info->setupOnDblClk           = kPrFalse;
    info->canSave                 = kPrFalse;
    info->canDelete               = kPrFalse;
    info->hasSourceSettingsEffect = kPrTrue;  // Binds dockable Effect Controls "Source" tab (A7S3.SRAWSourceSettings)
    info->hasPersistentData       = kPrTrue;
    info->dontCache               = kPrFalse;
    info->hasSetup                = kPrFalse; // Use dockable Effect Controls instead of blocking modal dialog
    info->keepLoaded              = kPrFalse;
    info->priority                = 100;
    info->canTrim                 = kPrFalse;
    info->canCalcSizes            = kPrFalse;
    if (stdParms && stdParms->imInterfaceVer >= IMPORTMOD_VERSION_6) {
        info->avoidAudioConform = kPrTrue;
    }
    return imIsCacheable;
}

static prMALError on_get_ind_format(csSDK_size_t index, imIndFormatRec *rec) {
    if (!rec) return imOtherErr;
    if (index != 0) return imBadFormatIndex;

    rec->filetype = kSrawFileType;
    rec->canWriteTimecode = kPrFalse;
    rec->flags = xfCanOpen | xfCanImport | xfCanReplace | xfIsMovie;

    std::snprintf(rec->FormatName, sizeof(rec->FormatName), "Sony 12-bit SRAW Video (.sraw)");
    std::snprintf(rec->FormatShortName, sizeof(rec->FormatShortName), "Sony SRAW");
    std::memset(rec->PlatformExtension, 0, sizeof(rec->PlatformExtension));
    static const char kExts[] = "sraw\0SRAW\0";
    std::memcpy(rec->PlatformExtension, kExts, sizeof(kExts));
    return malNoError;
}

static prMALError on_get_ind_pixel_format(csSDK_size_t idx, imIndPixelFormatRec *rec) {
    if (!rec) return imOtherErr;
    // Advertise BGRA_4444_32f (unclamped 32-bit float preserving >1.0f superwhites with active S-Cinetone/S-Log3/Rec.709 OETF)
    // and BGRA_4444_8u. Omit BGRA_4444_32f_Linear so Premiere Pro 27 does not force linear-only bypass of our RAW color science.
    switch (idx) {
        case 0:
            rec->outPixelFormat = PrPixelFormat_BGRA_4444_32f;
            return malNoError;
        case 1:
            rec->outPixelFormat = PrPixelFormat_BGRA_4444_8u;
            return malNoError;
        default:
            return imBadFormatIndex;
    }
}

static prMALError on_perform_source_settings_cmd(
    imFileAccessRec8 *accessRec,
    imSourceSettingsCommandRec *cmdRec)
{
    if (!cmdRec || !cmdRec->ioData ||
        cmdRec->inDataSize < static_cast<csSDK_int32>(sizeof(sraw::SourceSettingsCommandPacket))) {
        return imOtherErr;
    }
    auto *pkt = reinterpret_cast<sraw::SourceSettingsCommandPacket *>(cmdRec->ioData);
    std::string path = accessRec ? utf16_to_utf8(accessRec->filepath) : std::string{};
    sraw::ClipInfo ci;
    if (!path.empty()) {
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd >= 0) {
            sraw::parse_sraw_clip(fd, path, ci);
            ::close(fd);
        }
    }
    if (!ci.valid) {
        SrawPrivateState *st = unwrap_state(cmdRec->inPrivateData);
        if (st && st->clip.valid) {
            ci = st->clip;
            if (path.empty()) path = st->path;
        }
    }

    pkt->magic               = sraw::kSourceCmdMagic;
    pkt->clip_wb_kelvin      = (ci.valid && ci.wb_kelvin >= 2000U && ci.wb_kelvin <= 12000U) ? ci.wb_kelvin : 5500U;
    pkt->clip_iso            = (ci.valid && ci.iso > 0U) ? ci.iso : 800U;
    pkt->clip_base_iso       = ci.valid ? ci.effective_base_iso() : 800U;
    pkt->clip_exposure_index = ci.valid ? ci.effective_exposure_index() : pkt->clip_iso;
    pkt->is_slog3            = (ci.valid && ci.is_slog3_clip()) ? 1U : 0U;
    pkt->raw_fmt             = ci.valid ? ci.raw_fmt : 7U;
    pkt->active_w            = (ci.valid && ci.active_w > 0U) ? ci.active_w : 4240U;
    pkt->active_h            = (ci.valid && ci.active_h > 0U) ? ci.active_h : 2832U;
    std::memset(pkt->clip_path, 0, sizeof(pkt->clip_path));
    if (!path.empty()) {
        std::strncpy(pkt->clip_path, path.c_str(), sizeof(pkt->clip_path) - 1U);
    }
    sraw::init_default_raw_settings(pkt->default_prefs, pkt->clip_wb_kelvin);
    return malNoError;
}

static prMALError handle_prefs_common(
    imFileAccessRec8 *accessRec,
    imGetPrefsRec *prefsRec,
    SrawPrivateState *st)
{
    if (!prefsRec) return imOtherErr;
    if (prefsRec->prefs == nullptr) {
        prefsRec->prefsLength = static_cast<csSDK_int32>(sizeof(sraw::RawDecodeSettings));
        return malNoError;
    }
    if (prefsRec->prefsLength < sraw::kRawSettingsV1Bytes) {
        prefsRec->prefsLength = static_cast<csSDK_int32>(sizeof(sraw::RawDecodeSettings));
        return malNoError;
    }

    sraw::ClipInfo local_clip;
    std::string path = st ? st->path : (accessRec ? utf16_to_utf8(accessRec->filepath) : std::string{});
    if (st && st->clip.valid) {
        local_clip = st->clip;
    } else if (!path.empty()) {
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd >= 0) {
            sraw::parse_sraw_clip(fd, path, local_clip);
            ::close(fd);
        }
    }
    if (!local_clip.valid) {
        local_clip.active_w  = 4240U;
        local_clip.active_h  = 2832U;
        local_clip.raw_fmt   = 4U;
        local_clip.fps_num   = 25U;
        local_clip.fps_den   = 1U;
        local_clip.wb_kelvin = 5500U;
    }

    sraw::RawDecodeSettings working{};
    // Silent initialization on first import so batch imports never pop modal windows
    if (prefsRec->firstTime != 0) {
        sraw::init_default_raw_settings(working, local_clip.wb_kelvin);
        if (prefsRec->prefsLength < static_cast<csSDK_int32>(sizeof(sraw::RawDecodeSettings))) {
            working.version = 1U;
        }
        std::memcpy(prefsRec->prefs, &working,
                    std::min<size_t>(static_cast<size_t>(prefsRec->prefsLength), sizeof(sraw::RawDecodeSettings)));
        return malNoError;
    }

    sraw::unpack_raw_settings(prefsRec->prefs, prefsRec->prefsLength, local_clip.wb_kelvin, working);

    sraw::ColorOutputMode auto_mode = detect_color_mode(path, local_clip);
    std::string disp = basename_utf8(path);
#ifdef __APPLE__
    if (!sraw::show_source_settings_dialog(disp.c_str(), path.c_str(), local_clip, auto_mode, &working)) {
        return imCancel;
    }
#endif
    if (prefsRec->prefsLength < static_cast<csSDK_int32>(sizeof(sraw::RawDecodeSettings))) {
        working.version = 1U;
    }
    std::memcpy(prefsRec->prefs, &working,
                std::min<size_t>(static_cast<size_t>(prefsRec->prefsLength), sizeof(sraw::RawDecodeSettings)));
    return malNoError;
}

static prMALError on_get_prefs8(imFileAccessRec8 *accessRec, imGetPrefsRec *prefsRec) {
    return handle_prefs_common(accessRec, prefsRec, nullptr);
}

static prMALError on_get_instance_prefs(imFileAccessRec8 *accessRec, imGetInstancePrefsRec *instRec) {
    if (!instRec) return imOtherErr;
    SrawPrivateState *st = unwrap_state(instRec->privateData);
    return handle_prefs_common(accessRec, &instRec->prefsRec, st);
}

static prMALError on_open_file8(imStdParms *stdParms, imFileRef *outFileRef, imFileOpenRec8 *openRec) {
    if (!openRec || !outFileRef) return imBadFile;
    std::string path = utf16_to_utf8(openRec->fileinfo.filepath);
    if (path.empty() || !has_sraw_extension(path)) {
        return imBadFile;
    }

    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return imBadFile;

    uint8_t probe[16] = {0};
    if (!sraw::pread_exact(fd, probe, sizeof(probe), 0) ||
        !sraw::is_valid_sraw_magic(probe) ||
        sraw::rd_u32(probe + 8) != 3U) {
        ::close(fd);
        return imBadFile;
    }

    SrawPrivateState *st = get_or_create_state(stdParms, &openRec->privatedata);
    if (!st) {
        ::close(fd);
        return imMemErr;
    }
    {
        std::lock_guard<std::mutex> lk(st->io_mu);
        st->close_fd();
        st->path = path;
        st->sfd  = std::make_shared<SharedFd>(fd);
    }

    imFileRef handle = reinterpret_cast<imFileRef>(static_cast<intptr_t>(fd + 1));
    *outFileRef = handle;
    openRec->fileinfo.fileref = handle;
    openRec->fileinfo.filetype = kSrawFileType;
    return malNoError;
}

static prMALError on_quiet_file(imFileRef *fileRef, void *priv) {
    SrawPrivateState *st = unwrap_state(priv);
    if (st) {
        std::lock_guard<std::mutex> lk(st->io_mu);
        st->close_fd();
    } else if (fileRef && *fileRef != imInvalidHandleValue) {
        intptr_t raw = reinterpret_cast<intptr_t>(*fileRef);
        if (raw > 0) ::close(static_cast<int>(raw - 1));
    }
    if (fileRef) *fileRef = imInvalidHandleValue;
    return malNoError;
}

static prMALError on_close_file(imStdParms *stdParms, imFileRef *fileRef, void *priv) {
#ifdef __APPLE__
    if (g_prefetch_inflight.load(std::memory_order_acquire) > 0) {
        dispatch_sync(sraw_prefetch_queue(), ^{});
    }
#endif
    on_quiet_file(fileRef, priv);
    destroy_state(stdParms, priv);
    return malNoError;
}

static prMALError on_get_info8(imStdParms *stdParms, imFileAccessRec8 *accessRec, imFileInfoRec8 *infoRec) {
    if (!accessRec || !infoRec) return imBadFile;
    std::string path = utf16_to_utf8(accessRec->filepath);
    if (path.empty() || !has_sraw_extension(path)) {
        return imBadFile;
    }

    SrawPrivateState *st = get_or_create_state(stdParms, &infoRec->privatedata);
    if (!st) return imMemErr;

    std::lock_guard<std::mutex> lk(st->io_mu);
    if (st->path != path) {
        st->close_fd();
        st->path = path;
        st->clip = sraw::ClipInfo{};
    }
    int fd = st->ensure_fd_locked();
    if (fd < 0) return imBadFile;

    if (!st->clip.valid) {
        if (!sraw::parse_sraw_clip(fd, st->path, st->clip)) {
            st->close_fd();
            return imBadFile;
        }
        struct stat fst {};
        if (::fstat(fd, &fst) == 0) {
            st->mtime_sec = static_cast<int64_t>(fst.st_mtime);
        }
        st->color_mode = detect_color_mode(st->path, st->clip);
    }

    st->acquire_suites(stdParms);
    st->importer_id = infoRec->vidInfo.importerID;
    st->audio_pos = 0;

    if (stdParms && stdParms->imInterfaceVer >= IMPORTMOD_VERSION_6) {
        infoRec->accessModes = kSeparateSequentialAudio;
    } else {
        infoRec->accessModes = kRandomAccessImport;
    }

    // Video stream metadata
    infoRec->hasVideo                        = kPrTrue;
    infoRec->vidInfo.subType                 = (st->clip.raw_fmt == 4U) ? 'RDC4'
                                             : (st->clip.raw_fmt == 5U) ? 'RDC5'
                                             : (st->clip.raw_fmt == 6U) ? 'RDC6'
                                             : (st->clip.raw_fmt == 7U) ? 'RDC7' : 'RW16';
    copy_ascii_to_utf16(
        sraw::kSourceSettingsMatchName,
        infoRec->sourceSettingsMatchName,
        sizeof(infoRec->sourceSettingsMatchName) / sizeof(infoRec->sourceSettingsMatchName[0]));
    infoRec->vidInfo.imageWidth              = static_cast<csSDK_int32>(st->clip.active_w);
    infoRec->vidInfo.imageHeight             = static_cast<csSDK_int32>(st->clip.active_h);
    infoRec->vidInfo.depth                   = 32;
    infoRec->vidInfo.fieldType               = prFieldsNone;
    infoRec->vidInfo.isStill                 = kPrFalse;
    infoRec->vidInfo.noDuration              = imNoDurationFalse;
    infoRec->vidInfo.alphaType               = alphaNone;
    infoRec->vidInfo.pixelAspectNum          = 1;
    infoRec->vidInfo.pixelAspectDen          = 1;
    infoRec->vidInfo.supportsAsyncIO         = kPrFalse;
    infoRec->vidInfo.supportsGetSourceVideo  = kPrTrue;
    infoRec->vidInfo.hasPulldown             = kPrFalse;
    infoRec->hasDataRate                     = kPrTrue;

    infoRec->vidScale      = static_cast<csSDK_int32>(st->clip.fps_num);
    infoRec->vidSampleSize = static_cast<csSDK_int32>(st->clip.fps_den);
    infoRec->vidDuration   = static_cast<csSDK_int32>(st->clip.frames.size() * st->clip.fps_den);

    // Embedded unlimited AUD3 stream or companion Broadcast .WAV audio stream metadata
    uint16_t ach = st->clip.effective_audio_channels();
    if (st->clip.has_any_audio() && (ach == 1 || ach == 2 || ach == 6)) {
        infoRec->hasAudio            = kPrTrue;
        infoRec->audInfo.numChannels = ach;
        infoRec->audInfo.sampleRate  = static_cast<float>(st->clip.effective_audio_sr());
        infoRec->audInfo.sampleType  = kPrAudioSampleType_32BitFloat;
        infoRec->audDuration         = static_cast<PrAudioSample>(st->clip.effective_audio_frames());
    } else {
        infoRec->hasAudio = kPrFalse;
    }

    return malNoError;
}

static prMALError on_preferred_frame_size(imPreferredFrameSizeRec *rec) {
    if (!rec) return imOtherErr;
    SrawPrivateState *st = unwrap_state(rec->inPrivateData);
    if (!st || !st->clip.valid) return imOtherErr;

    switch (rec->inIndex) {
        case 0:
            rec->outWidth  = static_cast<csSDK_int32>(st->clip.active_w);
            rec->outHeight = static_cast<csSDK_int32>(st->clip.active_h);
            return imIterateFrameSizes;
        case 1:
            rec->outWidth  = static_cast<csSDK_int32>(std::max(2U, (st->clip.active_w / 2U) & ~1U));
            rec->outHeight = static_cast<csSDK_int32>(std::max(2U, (st->clip.active_h / 2U) & ~1U));
            return imIterateFrameSizes;
        case 2:
            rec->outWidth  = static_cast<csSDK_int32>(std::max(2U, (st->clip.active_w / 4U) & ~1U));
            rec->outHeight = static_cast<csSDK_int32>(std::max(2U, (st->clip.active_h / 4U) & ~1U));
            return malNoError;
        default:
            return imOtherErr;
    }
}

static prMALError on_get_time_info8(imTimeInfoRec8 *rec) {
    if (!rec) return imOtherErr;
    SrawPrivateState *st = unwrap_state(rec->privatedata);
    if (!st || !st->clip.valid) return imOtherErr;

    char tc_str[18] = {0};
    sraw::format_smpte_timecode(st->clip.tc_packed, st->clip.fps_num, st->clip.fps_den, tc_str);

    const char *reel = st->clip.reel_name[0] ? st->clip.reel_name : "A7S3RAW";
    std::snprintf(rec->orgreel, sizeof(rec->orgreel), "%s", reel);
    std::snprintf(rec->altreel, sizeof(rec->altreel), "%s", reel);
    std::snprintf(rec->orgtime, sizeof(rec->orgtime), "%s", tc_str);
    std::snprintf(rec->alttime, sizeof(rec->alttime), "%s", tc_str);
    const char *fmt_desc = (st->clip.raw_fmt == 4U) ? "RDC4 SRAW-LT Compressed Bayer RAW"
                         : (st->clip.raw_fmt == 5U) ? "RDC5 SRAW-LT v2 Compressed Bayer RAW"
                         : (st->clip.raw_fmt == 6U) ? "RDC6 SRAW-HQ Compressed Bayer RAW"
                         : (st->clip.raw_fmt == 7U) ? "RDC7 SRAW-LT v3 Compressed Bayer RAW"
                                                    : "Linear 16-bit Bayer RAW";
    char lens_str[96] = "";
    if (st->clip.lens_model[0] != '\0' || st->clip.f_number_x100 > 0U) {
        if (st->clip.lens_model[0] != '\0' && st->clip.f_number_x100 > 0U) {
            std::snprintf(lens_str, sizeof(lens_str), ", %s @ f/%.1f",
                          st->clip.lens_model, st->clip.f_number_x100 / 100.0);
        } else if (st->clip.lens_model[0] != '\0') {
            std::snprintf(lens_str, sizeof(lens_str), ", %s", st->clip.lens_model);
        } else {
            std::snprintf(lens_str, sizeof(lens_str), ", f/%.1f", st->clip.f_number_x100 / 100.0);
        }
    }
    std::string gamma_lbl = st->clip.friendly_gamma_label();
    uint32_t base_iso = st->clip.effective_base_iso();
    uint32_t shot_ei  = st->clip.effective_exposure_index();
    char iso_desc[48] = {0};
    if (shot_ei != base_iso) {
        std::snprintf(iso_desc, sizeof(iso_desc), "ISO %u [Base %u]", shot_ei, base_iso);
    } else {
        std::snprintf(iso_desc, sizeof(iso_desc), "Base ISO %u", base_iso);
    }
    std::snprintf(rec->logcomment, sizeof(rec->logcomment),
                  "Sony %u-bit %s (%ux%u, %s, %u/%us, %uK WB, %s%s)",
                  st->clip.bit_depth,
                  fmt_desc,
                  st->clip.active_w, st->clip.active_h,
                  iso_desc, st->clip.shutter_num, st->clip.shutter_den,
                  st->clip.wb_kelvin,
                  gamma_lbl.c_str(),
                  lens_str);
    return malNoError;
}

static prMALError on_analysis(imAnalysisRec *rec) {
    if (!rec || !rec->buffer || rec->buffersize <= 0) return malNoError;
    SrawPrivateState *st = unwrap_state(rec->privatedata);
    if (!st || !st->clip.valid) return malNoError;

    sraw::RawDecodeSettings unpacked_prefs{};
    const sraw::RawDecodeSettings *prefs =
        sraw::unpack_raw_settings(rec->prefs, static_cast<int32_t>(sizeof(sraw::RawDecodeSettings)), st->clip.wb_kelvin, unpacked_prefs)
            ? &unpacked_prefs
            : nullptr;
    sraw::ColorOutputMode cm = st->color_mode;
    if (prefs) {
        if (prefs->color_space == 1U)      cm = sraw::COLOR_REC709_SCENE;
        else if (prefs->color_space == 2U) cm = sraw::COLOR_SLOG3_SGAMUT3_CINE;
        else if (prefs->color_space == 3U) cm = sraw::COLOR_LINEAR_REC709;
        else if (prefs->color_space == 4U) cm = sraw::COLOR_REC709_STD;
    }

    const char *fmt_short = (st->clip.raw_fmt == 4U) ? "RDC4 SRAW-LT Bayer"
                          : (st->clip.raw_fmt == 5U) ? "RDC5 SRAW-LT v2 Bayer"
                          : (st->clip.raw_fmt == 6U) ? "RDC6 SRAW-HQ Bayer"
                          : (st->clip.raw_fmt == 7U) ? "RDC7 SRAW-LT v3 Bayer"
                                                     : "RAW16 Linear Bayer";
    const char *cs_label = (cm == sraw::COLOR_SLOG3_SGAMUT3_CINE) ? "S-Log3 / S-Gamut3.Cine"
                         : (cm == sraw::COLOR_LINEAR_REC709)      ? "Linear Rec.709 32f"
                         : (cm == sraw::COLOR_REC709_STD)         ? "Rec.709 Standard"
                                                                  : "Sony S-Cinetone 32f";
    const char *aud_label = st->clip.has_embedded_audio() ? " + Embedded 48kHz Audio"
                          : (st->clip.wav.valid ? " + Synced BWF WAV"
                          : (st->clip.mp4_aud.valid ? " + Synced MP4 48kHz Audio" : ""));
    uint32_t base_iso = st->clip.effective_base_iso();
    uint32_t disp_iso = (prefs && prefs->target_iso >= 50U) ? prefs->target_iso : st->clip.effective_exposure_index();
    char iso_part[48] = {0};
    if (disp_iso != base_iso) {
        std::snprintf(iso_part, sizeof(iso_part), "ISO %u [Base %u]", disp_iso, base_iso);
    } else {
        std::snprintf(iso_part, sizeof(iso_part), "Base ISO %u", base_iso);
    }
    uint32_t disp_k = (prefs && !prefs->use_as_shot_wb)
                          ? static_cast<uint32_t>(std::lround(prefs->wb_kelvin))
                          : st->clip.wb_kelvin;
    float ev = prefs ? prefs->exposure_ev : 0.0f;
    const char *lut_label = (prefs && prefs->lut_enabled && prefs->lut_path[0] != '\0') ? " + 3D LUT" : "";
    char lens_part[96] = "";
    if (st->clip.lens_model[0] != '\0') {
        if (st->clip.f_number_x100 > 0U) {
            std::snprintf(lens_part, sizeof(lens_part), ", %s f/%.1f",
                          st->clip.lens_model, st->clip.f_number_x100 / 100.0);
        } else {
            std::snprintf(lens_part, sizeof(lens_part), ", %s", st->clip.lens_model);
        }
    }

    std::snprintf(rec->buffer, static_cast<size_t>(rec->buffersize),
                  "Sony %u-bit %s (%s%s, %s, %+.2f EV, %uK WB%s), %zu frames%s",
                  st->clip.bit_depth,
                  fmt_short,
                  cs_label,
                  lut_label,
                  iso_part,
                  ev,
                  disp_k,
                  lens_part,
                  st->clip.frames.size(),
                  aud_label);
    return malNoError;
}

static prMALError on_data_rate_analysis(imDataRateAnalysisRec *rec) {
    if (!rec) return imOtherErr;
    SrawPrivateState *st = unwrap_state(rec->privatedata);
    if (!st || !st->clip.valid) return imOtherErr;

    size_t n = st->clip.frames.size();
    if (!rec->buffer) {
        rec->buffersize = static_cast<csSDK_uint32>(n * sizeof(imDataSample));
        return malNoError;
    }
    rec->baserate = 0;
    auto *samples = reinterpret_cast<imDataSample *>(rec->buffer);
    size_t max_n = std::min<size_t>(n, rec->buffersize / sizeof(imDataSample));
    for (size_t i = 0; i < max_n; ++i) {
        samples[i].sampledur  = st->clip.fps_den | 0x80000000U;
        samples[i].samplesize = st->clip.frames[i].payload_len;
    }
    return malNoError;
}

static prMALError on_get_source_video(imStdParms *stdParms, imSourceVideoRec *rec) {
    if (!rec || !rec->outFrame || rec->inNumFrameFormats <= 0 || !rec->inFrameFormats) {
        return imOtherErr;
    }
    SrawPrivateState *st = unwrap_state(rec->inPrivateData);
    if (!st || !st->clip.valid) return imOtherErr;

    st->acquire_suites(stdParms);
    if (!st->ppix_creator || !st->ppix_suite || !st->time_suite) return imOtherErr;

    PrTime ticks_per_sec = 254016000000LL;
    st->time_suite->GetTicksPerSecond(&ticks_per_sec);

    int64_t frame_idx = 0;
    if (rec->inFrameTime > 0 && ticks_per_sec > 0 && st->clip.fps_den > 0) {
        __int128 num = static_cast<__int128>(rec->inFrameTime) * static_cast<__int128>(st->clip.fps_num);
        __int128 den = static_cast<__int128>(ticks_per_sec) * static_cast<__int128>(st->clip.fps_den);
        frame_idx = static_cast<int64_t>((num + den / 2) / den);
    }
    if (frame_idx < 0) frame_idx = 0;
    if (frame_idx >= static_cast<int64_t>(st->clip.frames.size())) {
        frame_idx = static_cast<int64_t>(st->clip.frames.size()) - 1;
    }

    sraw::RawDecodeSettings unpacked_prefs{};
    const sraw::RawDecodeSettings *prefs =
        sraw::unpack_raw_settings(rec->prefs, rec->prefsSize, st->clip.wb_kelvin, unpacked_prefs)
            ? &unpacked_prefs
            : nullptr;
    if (st->clip.exposure_index >= 50U && st->clip.exposure_index != st->clip.iso) {
        if (!prefs) {
            sraw::init_default_raw_settings(unpacked_prefs, st->clip.wb_kelvin);
            prefs = &unpacked_prefs;
        }
        if (unpacked_prefs.target_iso == 0U) {
            unpacked_prefs.target_iso = st->clip.exposure_index;
        }
    }

    if (st->ppix_cache) {
        prSuiteError cache_rc = st->ppix_cache->GetFrameFromCache(
            static_cast<csSDK_uint32>(st->importer_id), kSrawPipelineCacheSalt, static_cast<csSDK_int32>(frame_idx),
            rec->inNumFrameFormats, rec->inFrameFormats,
            rec->outFrame,
            rec->prefs, rec->prefsSize);
        if (cache_rc == suiteError_NoError && *rec->outFrame) {
            return malNoError;
        }
    }

    // Respect Premiere Pro's own render-pass format order between BGRA_4444_8u (real-time Program Monitor playback,
    // 4x lower memory traffic & 0 CPU float->8u conversion!) and BGRA_4444_32f (Lumetri / Deep Color / Export),
    // falling back to BGRA_4444_32f_Linear only if Premiere offers neither 32f nor 8u.
    imFrameFormat chosen = rec->inFrameFormats[0];
    bool matched_fmt = false;
    for (csSDK_int32 i = 0; i < rec->inNumFrameFormats; ++i) {
        PrPixelFormat pf = rec->inFrameFormats[i].inPixelFormat;
        if (pf == PrPixelFormat_BGRA_4444_32f || pf == PrPixelFormat_BGRA_4444_8u) {
            chosen = rec->inFrameFormats[i];
            matched_fmt = true;
            break;
        }
    }
    if (!matched_fmt) {
        for (csSDK_int32 i = 0; i < rec->inNumFrameFormats; ++i) {
            if (rec->inFrameFormats[i].inPixelFormat == PrPixelFormat_BGRA_4444_32f_Linear) {
                chosen = rec->inFrameFormats[i];
                matched_fmt = true;
                break;
            }
        }
    }
    if (!matched_fmt) {
        chosen.inPixelFormat = PrPixelFormat_BGRA_4444_32f;
    }

    uint32_t dst_w = (chosen.inFrameWidth > 0)  ? static_cast<uint32_t>(chosen.inFrameWidth)  : st->clip.active_w;
    uint32_t dst_h = (chosen.inFrameHeight > 0) ? static_cast<uint32_t>(chosen.inFrameHeight) : st->clip.active_h;

    prRect bounds;
    prSetRect(&bounds, 0, 0, static_cast<csSDK_int32>(dst_w), static_cast<csSDK_int32>(dst_h));
    if (st->ppix_creator->CreatePPix(rec->outFrame, PrPPixBufferAccess_ReadWrite, chosen.inPixelFormat, &bounds) != suiteError_NoError ||
        !*rec->outFrame) {
        return imMemErr;
    }

    char *pix_ptr = nullptr;
    csSDK_int32 row_bytes = 0;
    st->ppix_suite->GetPixels(*rec->outFrame, PrPPixBufferAccess_ReadWrite, &pix_ptr);
    st->ppix_suite->GetRowBytes(*rec->outFrame, &row_bytes);
    if (!pix_ptr || row_bytes == 0) {
        st->ppix_suite->Dispose(*rec->outFrame);
        *rec->outFrame = nullptr;
        return imMemErr;
    }

    bool is_f32 = (chosen.inPixelFormat == PrPixelFormat_BGRA_4444_32f ||
                   chosen.inPixelFormat == PrPixelFormat_BGRA_4444_32f_Linear);
    bool force_lin709 = (chosen.inPixelFormat == PrPixelFormat_BGRA_4444_32f_Linear);
    bool bottom_up = (row_bytes > 0);
    bool wb_pre = ((st->clip.color_hint & 1U) != 0U);
    bool want_gpu = (!prefs || prefs->use_metal_gpu != 0U);

    // Normalize negative PPix row_bytes so Apple Metal GPU handles 100% of Premiere top-down & bottom-up PPix buffers!
    uint8_t    *gpu_dst_ptr   = reinterpret_cast<uint8_t *>(pix_ptr);
    csSDK_int32 gpu_row_bytes = row_bytes;
    bool        gpu_bottom_up = bottom_up;
    if (row_bytes < 0) {
        gpu_row_bytes = -row_bytes;
        gpu_dst_ptr   = reinterpret_cast<uint8_t *>(pix_ptr) + static_cast<int64_t>(dst_h - 1U) * row_bytes;
        gpu_bottom_up = true;
    }

    const sraw::FrameEntry &fe = st->clip.frames[static_cast<size_t>(frame_idx)];
    const uint64_t bayer_key = sraw::make_bayer_cache_key(
        st->path, st->clip.file_size, st->mtime_sec, static_cast<uint32_t>(frame_idx));

    int64_t prev_f = st->last_video_frame.exchange(frame_idx, std::memory_order_relaxed);
    bool sequential_play = (frame_idx == 0 || (prev_f >= 0 && frame_idx > prev_f && (frame_idx - prev_f) <= 2));

    bool gpu_done = false;
#ifdef __APPLE__
    if (want_gpu && gpu_row_bytes > 0) {
        // 1. Lock-free GPU Bayer LRU cache hit path (0 disk I/O + 0 unpack!)
        gpu_done = sraw::metal_decode_and_debayer_to_bgra(
            -1, 0ULL, 0U, nullptr,
            st->clip.raw_fmt,
            bayer_key,
            st->clip.width,
            st->clip.height,
            st->clip.active_w,
            st->clip.active_h,
            st->clip.black_level,
            st->clip.white_level,
            st->clip.wb_kelvin,
            st->color_mode,
            gpu_dst_ptr,
            gpu_row_bytes,
            dst_w,
            dst_h,
            is_f32,
            gpu_bottom_up,
            wb_pre,
            prefs,
            force_lin709,
            st->clip.iso);

        // 2. Cold GPU unpack + debayer in a single Metal command buffer (lock-free pread via refcounted SharedFd!)
        std::shared_ptr<SharedFd> sfd;
        if (!gpu_done) {
            sfd = st->acquire_shared_fd();
            if (sfd && sfd->fd >= 0) {
                gpu_done = sraw::metal_decode_and_debayer_to_bgra(
                    sfd->fd,
                    fe.file_offset + st->clip.frame_hdr_size,
                    fe.payload_len,
                    nullptr,
                    st->clip.raw_fmt,
                    bayer_key,
                    st->clip.width,
                    st->clip.height,
                    st->clip.active_w,
                    st->clip.active_h,
                    st->clip.black_level,
                    st->clip.white_level,
                    st->clip.wb_kelvin,
                    st->color_mode,
                    gpu_dst_ptr,
                    gpu_row_bytes,
                    dst_w,
                    dst_h,
                    is_f32,
                    gpu_bottom_up,
                    wb_pre,
                    prefs,
                    force_lin709,
                    st->clip.iso);
            }
        }

        // 3. Asynchronous 2-frame read-ahead GPU Bayer prefetch for silky-smooth 24/25/50/60p sequential playback!
        if (gpu_done && sequential_play &&
            static_cast<size_t>(frame_idx + 1) < st->clip.frames.size() &&
            g_prefetch_inflight.load(std::memory_order_relaxed) < 2) {
            if (!sfd) sfd = st->acquire_shared_fd();
            if (sfd && sfd->fd >= 0) {
                struct PrefetchItem {
                    uint64_t off;
                    uint32_t len;
                    uint64_t key;
                };
                PrefetchItem items[2]{};
                int n_items = 0;
                for (int64_t ahead = 1; ahead <= 2; ++ahead) {
                    size_t nf = static_cast<size_t>(frame_idx + ahead);
                    if (nf >= st->clip.frames.size()) break;
                    const sraw::FrameEntry &nfe = st->clip.frames[nf];
                    items[n_items++] = PrefetchItem{
                        nfe.file_offset + st->clip.frame_hdr_size,
                        nfe.payload_len,
                        sraw::make_bayer_cache_key(st->path, st->clip.file_size, st->mtime_sec, static_cast<uint32_t>(nf))
                    };
                }
                if (n_items > 0) {
                    uint32_t p_fmt = st->clip.raw_fmt;
                    uint32_t p_w   = st->clip.width;
                    uint32_t p_h   = st->clip.height;
                    PrefetchItem it0 = items[0];
                    PrefetchItem it1 = items[1];
                    g_prefetch_inflight.fetch_add(1, std::memory_order_relaxed);
                    dispatch_async(sraw_prefetch_queue(), ^{
                        sraw::metal_prefetch_bayer_to_cache(sfd->fd, it0.off, it0.len, p_fmt, it0.key, p_w, p_h);
                        if (n_items > 1) {
                            sraw::metal_prefetch_bayer_to_cache(sfd->fd, it1.off, it1.len, p_fmt, it1.key, p_w, p_h);
                        }
                        g_prefetch_inflight.fetch_sub(1, std::memory_order_relaxed);
                    });
                }
            }
        }
    }
#endif
    if (!gpu_done) {
        std::shared_ptr<const std::vector<uint16_t>> bayer;
        std::shared_ptr<SharedFd> sfd = st->acquire_shared_fd();
        if (sfd && sfd->fd >= 0) {
            bayer = sraw::get_cached_or_decode_bayer_u16(
                sfd->fd, st->clip, static_cast<uint32_t>(frame_idx), bayer_key);
        }
        if (!bayer || bayer->empty()) {
            st->ppix_suite->Dispose(*rec->outFrame);
            *rec->outFrame = nullptr;
            return imBadFile;
        }
        sraw::debayer_to_bgra(
            bayer->data(),
            st->clip.width,
            st->clip.active_w,
            st->clip.active_h,
            st->clip.black_level,
            st->clip.white_level,
            st->clip.wb_kelvin,
            st->color_mode,
            reinterpret_cast<uint8_t *>(pix_ptr),
            row_bytes,
            dst_w,
            dst_h,
            is_f32,
            bottom_up,
            wb_pre,
            prefs,
            force_lin709,
            st->clip.iso);
    }

    if (st->ppix_cache) {
        st->ppix_cache->AddFrameToCache(
            static_cast<csSDK_uint32>(st->importer_id), kSrawPipelineCacheSalt, *rec->outFrame,
            static_cast<csSDK_int32>(frame_idx),
            rec->prefs, rec->prefsSize);
    }

    return malNoError;
}

static prMALError on_import_audio7(imImportAudioRec7 *audioRec) {
    if (!audioRec || !audioRec->buffer || audioRec->size <= 0) return malNoError;
    SrawPrivateState *st = unwrap_state(audioRec->privateData);
    if (!st || !st->clip.valid || !st->clip.has_any_audio()) return malNoError;

    int64_t start_pos = (audioRec->position < 0)
                            ? static_cast<int64_t>(st->audio_pos)
                            : static_cast<int64_t>(audioRec->position);
    int64_t req_frames = static_cast<int64_t>(audioRec->size);
    uint64_t tot_frames = st->clip.effective_audio_frames();
    st->audio_pos = static_cast<PrAudioSample>(
        std::min<int64_t>(static_cast<int64_t>(tot_frames), start_pos + req_frames));

    std::shared_ptr<SharedFd> sraw_sfd;
    std::shared_ptr<SharedFd> comp_sfd;
    int sfd = -1;
    int cfd = -1;
    if (st->clip.has_embedded_audio()) {
        sraw_sfd = st->acquire_shared_fd();
        if (!sraw_sfd || sraw_sfd->fd < 0) return imDiskErr;
        sfd = sraw_sfd->fd;
    } else {
        comp_sfd = st->acquire_companion_audio_fd();
        if (comp_sfd) cfd = comp_sfd->fd;
    }
    if (!sraw::read_clip_audio_planar_f32(sfd, st->clip, start_pos, req_frames,
                                          audioRec->buffer, st->clip.effective_audio_channels(), cfd)) {
        return imDiskErr;
    }
    return malNoError;
}

} // namespace

extern "C" DllExport PREMPLUGENTRY xImportEntry(
    csSDK_int32 selector,
    imStdParms *stdParms,
    void *param1,
    void *param2)
{
    try {
        switch (selector) {
            case imInit:
                return on_init(stdParms, reinterpret_cast<imImportInfoRec *>(param1));
            case imShutdown:
#ifdef __APPLE__
                dispatch_sync(sraw_prefetch_queue(), ^{});
#endif
                return malNoError;
            case imGetSupports7:
                return malSupports7;
            case imGetSupports8:
                return malSupports8;
            case imGetSupportsPerInstancePrefs:
                return malSupportsPerInstancePrefs;
            case imGetPrefs8:
                return on_get_prefs8(reinterpret_cast<imFileAccessRec8 *>(param1),
                                     reinterpret_cast<imGetPrefsRec *>(param2));
            case imGetInstancePrefs:
                return on_get_instance_prefs(reinterpret_cast<imFileAccessRec8 *>(param1),
                                             reinterpret_cast<imGetInstancePrefsRec *>(param2));
            case imPerformSourceSettingsCommand:
                return on_perform_source_settings_cmd(reinterpret_cast<imFileAccessRec8 *>(param1),
                                                      reinterpret_cast<imSourceSettingsCommandRec *>(param2));
            case imGetIndFormat:
                return on_get_ind_format(reinterpret_cast<csSDK_size_t>(param1),
                                         reinterpret_cast<imIndFormatRec *>(param2));
            case imGetIndPixelFormat:
                return on_get_ind_pixel_format(reinterpret_cast<csSDK_size_t>(param1),
                                               reinterpret_cast<imIndPixelFormatRec *>(param2));
            case imOpenFile8:
                return on_open_file8(stdParms,
                                     reinterpret_cast<imFileRef *>(param1),
                                     reinterpret_cast<imFileOpenRec8 *>(param2));
            case imQuietFile:
                return on_quiet_file(reinterpret_cast<imFileRef *>(param1), param2);
            case imCloseFile:
                return on_close_file(stdParms, reinterpret_cast<imFileRef *>(param1), param2);
            case imGetInfo8:
                return on_get_info8(stdParms,
                                    reinterpret_cast<imFileAccessRec8 *>(param1),
                                    reinterpret_cast<imFileInfoRec8 *>(param2));
            case imGetPreferredFrameSize:
                return on_preferred_frame_size(reinterpret_cast<imPreferredFrameSizeRec *>(param1));
            case imGetTimeInfo8:
                return on_get_time_info8(reinterpret_cast<imTimeInfoRec8 *>(param2));
            case imAnalysis:
                return on_analysis(reinterpret_cast<imAnalysisRec *>(param2));
            case imDataRateAnalysis:
                return on_data_rate_analysis(reinterpret_cast<imDataRateAnalysisRec *>(param2));
            case imGetSourceVideo:
                return on_get_source_video(stdParms, reinterpret_cast<imSourceVideoRec *>(param2));
            case imImportAudio7:
                return on_import_audio7(reinterpret_cast<imImportAudioRec7 *>(param2));
            default:
                return imUnsupported;
        }
    } catch (...) {
        return imOtherErr;
    }
}
