#ifndef A7S3_SRAW_RECORDER_H
#define A7S3_SRAW_RECORDER_H

/*
 * sraw_recorder.h — In-Camera 12-bit Compressed Bayer SRAW v3 (.SRAW) + 48 kHz BWF (.WAV) Recorder
 * for Sony A7S III (ILCE-7SM3, FW 5.01, BIONZ XR CXD90057 + IMX510 12 MP 3:2 Full-Frame Sensor).
 *
 * Architecture:
 * - Zero CP firmware code changes: reads hardware CAMLV / CAM_RDC 12-bit RDC6 (128 B = 64x2 RGGB)
 *   dual ping-pong DDR buffers directly from A7S III FW 5.01 CAMLV ring banks (0x0119c1e8, stride 136).
 * - Shared Write-Back Cached DMM unit 0x192 (29.00 MiB) + channel-5 /dev/pcidma spinlock so
 *   60 Hz ARRI False Color / Luma Waveform and 12-bit SRAW DMA run concurrently with zero contention.
 * - Zero-tear dual-slot VSYNC detection: polls 256 B head hashes of slot0 & slot1 (~12 us); when
 *   CP starts writing slot[s], DMAs completed slot[1 - s] into cached DMM and verifies head stability.
 * - 96 MiB (fallback 64 MiB) anonymous RAM byte-stream ring buffer + 4 MiB aligned streaming card
 *   writer using libInfraFsys.so (Fsys_EnterMovieRec + Fsys_PGEnter + Fsys_Write + Fsys_Seek).
 * - Synchronized 48 kHz 16-bit Stereo Broadcast Wave (.WAV) via AV-CAM ADT router (0x827F0741),
 *   buffered 100% in RAM (24 MiB = ~125 s) during video capture for zero card fragmentation.
 */

#include <stdint.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace sraw {

static const uint32_t kCpRingSlotsVa      = 0x0119c1e8U; // A7S III FW 5.01 CAMLV Bank 1 (0x0119a208 + 1*0x1fe0)
static const uint32_t kCpRingSlotStride   = 136U;
static const uint32_t kCpRingSlotCount    = 6U;   // Verified 2..6 x 136 B = 816 B table on A7S III FW 5.01
static const uint32_t kCpRingSlotsReadLen = 832U; // 816 B rounded to 64 B DMA alignment

static const uint32_t kSrawHdrBytes       = 4096U;
static const uint32_t kSrawFrameHdrBytes  = 64U;
static const uint32_t kSrawFrameMagic     = 0x334D5246U; // "FRM3"
static const uint32_t kSrawAudioMagic     = 0x33445541U; // "AUD3"
static const uint32_t kSrawIndxHdrBytes   = 32U;
static const uint32_t kSrawIndxEntryBytes = 16U;
static const uint32_t kSrawMaxIndexFrames = 65536U;      // 1 MiB index (~45 min @ 24p)
static const uint32_t kAlignedIoChunk     = 4U * 1024U * 1024U; // 4 MiB streaming write unit
static const uint32_t kProbeBytes         = 256U;

// Shared cached DMM unit 0x192 layout (pool size on A7S III FW 5.01 = 20.00 MiB = 0x1400000):
//   0x0000000 .. 0x0010000 (64 KiB)    : Exposure Assist UYVY chunk (60 KB)
//   0x0010000 .. 0x0011000 (4 KiB)     : SRAW 256 B VSYNC probe & CP patch scratch
//   0x0011000 .. 0x0C91000 (12.50 MiB) : SRAW full-frame RDC6 DMA slot 0 (fits 4288x2848 = 12.21 MB)
//   0x0C91000 .. 0x1231000 (5.625 MiB) : SRAW LT (RDC4 56B/tile) encoded output buffer (fits 5.34 MB in 20 MiB DMM!)
static const uint32_t kDmmAssistOffset = 0x0000000U;
static const uint32_t kDmmProbeOffset  = 0x0010000U;
static const uint32_t kDmmSlot0Offset  = 0x0011000U;
static const uint32_t kDmmSlot1Offset  = 0x0C91000U;
static const uint32_t kDmmSlotCap      = 0x0C80000U; // 13,107,200 B
static const uint32_t kDmmLtOutOffset  = 0x0C91000U;
static const uint32_t kDmmLtOutCap     = 0x05A0000U; // 5,898,240 B

// libInfraFsys.so fixed symbol offsets on A7S III FW 5.01
typedef uint32_t (*FsysGetMountDrivesFn)(void);
typedef int      (*FsysOpenFn)(const char *path, uint64_t *fd_out, int flags);
typedef int      (*FsysCloseFn)(uint64_t fd);
typedef int      (*FsysReadFn)(uint64_t fd, void *buf, uint32_t len);
typedef int      (*FsysWriteFn)(uint64_t fd, const void *buf, uint32_t len);
typedef int      (*FsysSeekFn)(uint64_t fd, int64_t offset, int32_t whence, uint64_t *out_pos);
typedef int      (*FsysFlushFn)(uint64_t fd);
typedef int      (*FsysRemoveFn)(const char *path);
typedef int      (*FsysMkdirFn)(const char *path);
typedef int      (*FsysMovieRecFn)(char drive);
typedef int      (*SenDmaTransferFn)(int dir, uint64_t src, uint64_t dst, uint32_t len);

// dataflowInfraFramework.so fixed symbol offsets on A7S III FW 5.01 (for 48 kHz ADT audio)
typedef void (*DfCtorFn)(void *obj);
typedef void (*DfDtorFn)(void *obj);
typedef int  (*DfMsgSetDataFn)(void *msg, void *data, uint16_t len);
typedef int  (*DfMsgSetU32Fn)(void *msg, uint32_t id);
typedef int  (*DfSenderSendAsyncFn)(void *sender, uint32_t dst_id, void *df_msg);

struct LocalTime {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  min;
    uint8_t  sec;
    uint8_t  pad[9];
};
typedef int (*MprGetLtmFn)(LocalTime *out_ltm);

// Low-level freestanding helpers (no libc calls)
static inline void sraw_zero(void *dst, uint64_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (((uintptr_t)p & 7U) && n) { *p++ = 0; --n; }
    uint64_t *p64 = (uint64_t *)p;
    while (n >= 8ULL) { *p64++ = 0ULL; n -= 8ULL; }
    p = (uint8_t *)p64;
    while (n--) *p++ = 0;
}

static inline void sraw_copy(void *dst, const void *src, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7U) == 0U) {
        uint64_t *d64 = (uint64_t *)d;
        const uint64_t *s64 = (const uint64_t *)s;
        while (n >= 32ULL) {
            uint64_t a = s64[0], b = s64[1], c = s64[2], e = s64[3];
            d64[0] = a; d64[1] = b; d64[2] = c; d64[3] = e;
            d64 += 4; s64 += 4; n -= 32ULL;
        }
        while (n >= 8ULL) { *d64++ = *s64++; n -= 8ULL; }
        d = (uint8_t *)d64;
        s = (const uint8_t *)s64;
    }
    while (n--) *d++ = *s++;
}

static inline uint32_t sraw_strlen(const char *s) {
    uint32_t n = 0;
    if (!s) return 0;
    while (s[n]) ++n;
    return n;
}

static inline void put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
}

static inline void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
    p[2] = (uint8_t)((v >> 16) & 0xffU);
    p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static inline void put_u64_le(uint8_t *p, uint64_t v) {
    put_u32_le(p, (uint32_t)(v & 0xffffffffULL));
    put_u32_le(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t get_u64_le(const uint8_t *p) {
    return (uint64_t)get_u32_le(p) | ((uint64_t)get_u32_le(p + 4) << 32);
}

static inline uint16_t get_u16_be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t get_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t fnv1a_64(const uint8_t *p, uint64_t n) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint64_t i = 0; i < n; ++i) {
        h ^= (uint64_t)p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

struct StrBuf {
    char *buf;
    int   cap;
    int   len;
};

static inline void sb_init(StrBuf &sb, char *b, int c) {
    sb.buf = b;
    sb.cap = c;
    sb.len = 0;
    if (c > 0) b[0] = 0;
}

static inline void sb_str(StrBuf &sb, const char *s) {
    if (!s) return;
    while (*s && sb.len + 1 < sb.cap) {
        sb.buf[sb.len++] = *s++;
    }
    if (sb.cap > 0) sb.buf[sb.len] = 0;
}

static inline void sb_ch(StrBuf &sb, char c) {
    if (sb.len + 1 < sb.cap) {
        sb.buf[sb.len++] = c;
        sb.buf[sb.len] = 0;
    }
}

static inline void sb_u64(StrBuf &sb, uint64_t v) {
    char tmp[24];
    int p = 23;
    tmp[p] = 0;
    if (v == 0) {
        tmp[--p] = '0';
    } else {
        while (v > 0 && p > 0) {
            tmp[--p] = (char)('0' + (v % 10ULL));
            v /= 10ULL;
        }
    }
    sb_str(sb, tmp + p);
}

static inline void sb_u32_pad(StrBuf &sb, uint32_t v, int width) {
    char tmp[16];
    for (int i = width - 1; i >= 0; --i) {
        tmp[i] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    tmp[width] = 0;
    sb_str(sb, tmp);
}

static inline void sb_hex(StrBuf &sb, uint64_t v, int digits) {
    static const char H[] = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; --i) {
        sb_ch(sb, H[(v >> (i * 4)) & 0xfU]);
    }
}

static inline uint8_t to_bcd(uint32_t v) {
    return (uint8_t)(((v / 10U) << 4) | (v % 10U));
}

// Spinlocks for shared /dev/pcidma channel 5 and shared DMM unit 0x192
static volatile uint32_t g_pcidma_lock = 0;
static volatile uint32_t g_dmm_lock    = 0;

static inline void spin_lock(volatile uint32_t *lk) {
    while (__sync_lock_test_and_set(lk, 1U) != 0U) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static inline void spin_unlock(volatile uint32_t *lk) {
    __sync_lock_release(lk);
}

// Host hooks supplied by og_menu_daemon.cpp
struct HostHooks {
    long     (*sc4)(long n, long a, long b, long c, long d);
    long     (*sc6)(long n, long a, long b, long c, long d, long e, long f);
    uint64_t (*find_module_base)(const char *name);
    void    *(*dlopen_fn)(const char *filename, int flags);
    int      (*pthread_create_fn)(uint64_t *thread, const void *attr, void *(*fn)(void *), void *arg);
    int      (*sen_control_cache_cp)(int dir, uint64_t cp_addr, uint32_t size);
    uint64_t (*dmm_alloc_192)(uint32_t min_size, uint32_t *out_handle, uint32_t *out_got_size);
    void     (*dmm_free_192)(uint32_t handle);
    void     (*inv_dcache)(const void *addr, uint32_t len);
    int      (*osal_dyn_id)(uint32_t cmd, uint32_t type, uint64_t arg);
    int      (*osal_valloc)(uint32_t dst_id, void **out_msg, uint32_t size, uint32_t wait);
    void     (*osal_set_src)(void *msg, uint32_t src_id);
    int      (*osal_snd)(uint32_t dst_id, void *msg);
    int      (*osal_rcv_tmo)(uint32_t msgq_id, void **out_msg, uint32_t timeout_ms);
    int      (*osal_free)(uint32_t id, void *msg);
    void     (*ensure_osal_init)(void);
    void     (*show_toast)(const char *text, uint32_t duration_ms);
    void     (*present_player_frame)(const uint16_t *fb_640x480);
    uint64_t appfw_base;
    uint64_t mpr_base;
};

static HostHooks g_host;
static int       g_host_ready = 0;

// Shared DMM unit 0x192 state
static int       g_dmm_refs       = 0;
static long      g_dmm_mem_fd     = -1;
static int       g_dmm_map_kind   = 0; // 2 = /dev/stream2 (cached), 1 = /dev/mem
static uint32_t  g_dmm_handle     = 0;
static uint64_t  g_dmm_pa       = 0;
static uint8_t  *g_dmm_va       = 0;
static uint64_t  g_dmm_map_base = 0;
static uint64_t  g_dmm_map_len  = 0;
static uint32_t  g_dmm_got_size = 0;

static inline uint64_t now_ns(void) {
    struct { long tv_sec; long tv_nsec; } ts = {0, 0};
    g_host.sc4(113 /* clock_gettime */, 1 /* CLOCK_MONOTONIC */, (long)&ts, 0, 0);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t realtime_sec(void) {
    struct { long tv_sec; long tv_nsec; } ts = {0, 0};
    g_host.sc4(113 /* clock_gettime */, 0 /* CLOCK_REALTIME */, (long)&ts, 0, 0);
    return (ts.tv_sec > 0) ? (uint64_t)ts.tv_sec : 0ULL;
}

static inline void sleep_us(uint32_t usec) {
    struct { long tv_sec; long tv_nsec; } req;
    req.tv_sec = (long)(usec / 1000000U);
    req.tv_nsec = (long)((usec % 1000000U) * 1000U);
    g_host.sc4(101 /* nanosleep */, (long)&req, 0, 0, 0);
}

static inline int pcidma_read_locked(long dma_fd, uint64_t cp_src, uint64_t ap_dst, uint32_t size) {
    if (dma_fd < 0) return -1;
    struct {
        uint8_t  b0;
        uint8_t  chan;
        uint8_t  dir;
        uint8_t  b3;
        uint32_t size;
        uint64_t src;
        uint64_t dst;
    } req;
    req.b0   = 0x00;
    req.chan = 0x05;
    req.dir  = 0x00;
    req.b3   = 0x00;
    req.size = size;
    req.src  = cp_src;
    req.dst  = ap_dst;
    spin_lock(&g_pcidma_lock);
    long rc = g_host.sc4(29 /* ioctl */, dma_fd, 0x40185001UL, (long)&req, 0);
    spin_unlock(&g_pcidma_lock);
    return (rc == 0) ? 0 : -2;
}

static inline int shared_dmm_acquire(uint64_t *out_pa, uint8_t **out_va, uint32_t *out_size) {
    if (!g_host_ready) return -1;
    spin_lock(&g_dmm_lock);
    if (g_dmm_refs > 0 && g_dmm_va) {
        ++g_dmm_refs;
        *out_pa = g_dmm_pa;
        *out_va = g_dmm_va;
        *out_size = g_dmm_got_size;
        spin_unlock(&g_dmm_lock);
        return 0;
    }
    if (g_dmm_mem_fd < 0) {
        // /dev/mem opened O_RDWR without O_SYNC maps DMM 0x192 as MT_NORMAL_NC Write-Combine (~2 GB/s 256-bit LDP Q bursts)
        g_dmm_mem_fd = g_host.sc4(56, -100, (long)"/dev/mem", 2, 0);
    }
    if (g_dmm_mem_fd < 0) {
        spin_unlock(&g_dmm_lock);
        return -2;
    }
    uint32_t handle = 0;
    uint32_t got_sz = 0;
    uint64_t pa = g_host.dmm_alloc_192(61440U, &handle, &got_sz);
    if (!pa || got_sz < 65536U) {
        spin_unlock(&g_dmm_lock);
        return -3;
    }
    uint64_t poff = pa & 0xfffULL;
    uint64_t pbase = pa - poff;
    uint64_t mlen = ((uint64_t)got_sz + poff + 0xfffULL) & ~0xfffULL;
    long mr = g_host.sc6(222 /* mmap */, 0, (long)mlen, 3 /* PROT_READ|PROT_WRITE */, 1 /* MAP_SHARED */, g_dmm_mem_fd, (long)pbase);
    if (mr <= 0 || (uint64_t)mr >= 0xfffffffffffff000ULL) {
        g_host.dmm_free_192(handle);
        spin_unlock(&g_dmm_lock);
        return -4;
    }
    g_dmm_handle   = handle;
    g_dmm_pa       = pa;
    g_dmm_map_base = (uint64_t)mr;
    g_dmm_map_len  = mlen;
    g_dmm_va       = (uint8_t *)(g_dmm_map_base + poff);
    g_dmm_map_kind = 1;
    g_dmm_got_size = got_sz;
    g_dmm_refs     = 1;
    __asm__ volatile("dsb sy" ::: "memory");
    *out_pa = g_dmm_pa;
    *out_va = g_dmm_va;
    *out_size = g_dmm_got_size;
    spin_unlock(&g_dmm_lock);
    return 0;
}

static inline void shared_dmm_release(void) {
    spin_lock(&g_dmm_lock);
    if (g_dmm_refs > 0) {
        --g_dmm_refs;
        if (g_dmm_refs == 0) {
            if (g_dmm_map_base) {
                g_host.sc4(215 /* munmap */, (long)g_dmm_map_base, (long)g_dmm_map_len, 0, 0);
                g_dmm_map_base = 0;
                g_dmm_map_len = 0;
                g_dmm_va = 0;
            }
            if (g_dmm_handle) {
                g_host.dmm_free_192(g_dmm_handle);
                g_dmm_handle = 0;
                g_dmm_pa = 0;
                g_dmm_got_size = 0;
            }
            if (g_dmm_mem_fd >= 0) {
                g_host.sc4(57, g_dmm_mem_fd, 0, 0, 0);
                g_dmm_mem_fd = -1;
            }
        }
    }
    spin_unlock(&g_dmm_lock);
}

// Fsys & Dataflow resolved pointers
struct FsysApi {
    int                  ok;
    uint64_t             base;
    FsysGetMountDrivesFn get_drives;
    FsysOpenFn           open_fn;
    FsysCloseFn          close_fn;
    FsysReadFn           read_fn;
    FsysWriteFn          write_fn;
    FsysSeekFn           seek_fn;
    FsysFlushFn          flush_fn;
    FsysRemoveFn         remove_fn;
    FsysMkdirFn          mkdir_fn;
    FsysMovieRecFn       enter_movie_rec;
    FsysMovieRecFn       exit_movie_rec;
    FsysMovieRecFn       pg_enter;
    FsysMovieRecFn       pg_exit;
};

struct DfApi {
    int                  ok;
    uint64_t             base;
    DfCtorFn             msg_ctor;
    DfDtorFn             msg_dtor;
    DfMsgSetDataFn       msg_set_data;
    DfMsgSetU32Fn        msg_set_src;
    DfMsgSetU32Fn        msg_set_reply;
    DfCtorFn             sender_ctor;
    DfDtorFn             sender_dtor;
    DfSenderSendAsyncFn  sender_send_async;
};

static FsysApi g_fsys;
static DfApi   g_df;
static SenDmaTransferFn g_sen_dma_transfer = 0;

static void ensure_apis_resolved(void) {
    if (!g_host_ready || !g_host.find_module_base) return;
    if (!g_sen_dma_transfer) {
        uint64_t sb = g_host.find_module_base("libsencore.so");
        if (sb) {
            g_sen_dma_transfer = (SenDmaTransferFn)(sb + 0x013d90ULL);
        }
    }
    if (!g_fsys.ok && g_host_ready) {
        uint64_t b = g_host.find_module_base("libInfraFsys.so");
        if (!b && g_host.dlopen_fn) {
            g_host.dlopen_fn("/usr/lib/libInfraFsys.so", 2);
            b = g_host.find_module_base("libInfraFsys.so");
        }
        if (b) {
            g_fsys.base            = b;
            g_fsys.get_drives      = (FsysGetMountDrivesFn)(b + 0x035884ULL);
            g_fsys.open_fn         = (FsysOpenFn)(b + 0x035e90ULL);
            g_fsys.close_fn        = (FsysCloseFn)(b + 0x036004ULL);
            g_fsys.read_fn         = (FsysReadFn)(b + 0x036120ULL);
            g_fsys.write_fn        = (FsysWriteFn)(b + 0x03630cULL);
            g_fsys.seek_fn         = (FsysSeekFn)(b + 0x036c58ULL);
            g_fsys.flush_fn        = (FsysFlushFn)(b + 0x037098ULL);
            g_fsys.remove_fn       = (FsysRemoveFn)(b + 0x037510ULL);
            g_fsys.mkdir_fn        = (FsysMkdirFn)(b + 0x037c60ULL);
            g_fsys.enter_movie_rec = (FsysMovieRecFn)(b + 0x039c48ULL);
            g_fsys.exit_movie_rec  = (FsysMovieRecFn)(b + 0x039d98ULL);
            g_fsys.pg_enter        = (FsysMovieRecFn)(b + 0x03a678ULL);
            g_fsys.pg_exit         = (FsysMovieRecFn)(b + 0x03a86cULL);
            g_fsys.ok              = 1;
        }
    }
    if (!g_df.ok && g_host_ready) {
        uint64_t b = g_host.find_module_base("dataflowInfraFramework.so");
        if (!b && g_host.dlopen_fn) {
            g_host.dlopen_fn("/usr/lib/dataflowInfraFramework.so", 2);
            b = g_host.find_module_base("dataflowInfraFramework.so");
        }
        if (b) {
            g_df.base              = b;
            g_df.msg_dtor          = (DfDtorFn)(b + 0x03296cULL);
            g_df.msg_ctor          = (DfCtorFn)(b + 0x032998ULL);
            g_df.msg_set_src       = (DfMsgSetU32Fn)(b + 0x032bd4ULL);
            g_df.msg_set_data      = (DfMsgSetDataFn)(b + 0x032ce4ULL);
            g_df.msg_set_reply     = (DfMsgSetU32Fn)(b + 0x032e18ULL);
            g_df.sender_dtor       = (DfDtorFn)(b + 0x034828ULL);
            g_df.sender_ctor       = (DfCtorFn)(b + 0x034854ULL);
            g_df.sender_send_async = (DfSenderSendAsyncFn)(b + 0x034890ULL);
            g_df.ok                = 1;
        }
    }
}

// Recorder global state
static volatile uint32_t g_rec_mode               = 0U; // 0=Off (MP4), 1=SRAW LT (RDC7+MP4), 2=SRAW HQ (RDC6+MP4), 3=Auto (CFX->HQ, SD->LT)
static volatile uint32_t g_rec_state              = 0U; // 0=IDLE, 1=STARTING, 2=RECORDING, 3=FINALIZING
static volatile uint32_t g_active_raw_fmt         = 6U; // 4=RDC4, 5=RDC5, 6=RDC6 (SRAW HQ), 7=RDC7 (SRAW LT v3)
static volatile uint32_t g_simultaneous_mp4       = 0U; // 1=Simultaneous XAVC .MP4 + .SRAW (native Sony camera playback!)
static volatile uint32_t g_force_raw_fmt_override = 0U; // Optional diagnostic override (4, 5, 6, or 7)
static volatile uint32_t g_stop_requested         = 0U;

// libmpr.so .got.plt Fsys hook state for 100% synchronized simultaneous XAVC .MP4 + 12-bit .SRAW recording
static volatile uint32_t g_mpr_hooks_installed     = 0U;
static volatile uint32_t g_mpr_mrec_active         = 0U;
static volatile uint32_t g_mpr_pg_active           = 0U;
static volatile uint32_t g_mpr_mp4_active          = 0U;
static volatile uint64_t g_mpr_mp4_fd              = 0ULL;
static volatile uint32_t g_mpr_stream_is_rsv       = 0U;
static volatile uint64_t g_mpr_preopened_fd        = 0ULL;
static volatile uint32_t g_mpr_has_preopened_fd    = 0U;
static volatile char     g_mpr_last_drive          = 'A';
static volatile char     g_mpr_mp4_drive           = 'A';
static volatile int      g_mpr_mp4_is_sd           = 1;
static char              g_mpr_target_sraw_path[128] = {0};
static char              g_mpr_target_wav_path[128]  = {0};
static char              g_mpr_target_clip_name[48]  = {0};
static char              g_mpr_target_wav_name[48]   = {0};
static volatile uint32_t g_sraw_pg_stream_drained  = 1U;
static volatile uint32_t g_sraw_file_closed        = 1U;
static volatile uint32_t g_mpr_log_lines           = 0U;

static inline int request_start(uint32_t force_mode, int simultaneous_mp4);
static inline void request_stop(void);
static inline void player_close(void);
static inline int is_recording_simultaneous(void);

typedef uint64_t (*FsysRaw8Fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

static inline char ascii_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

static int str_contains_ci(const char *hay, const char *needle_upper) {
    if (!hay || !needle_upper) return 0;
    for (uint32_t i = 0U; hay[i]; ++i) {
        uint32_t j = 0U;
        while (needle_upper[j] && hay[i + j] && ascii_upper(hay[i + j]) == needle_upper[j]) {
            ++j;
        }
        if (!needle_upper[j]) return 1;
    }
    return 0;
}

static void log_mpr_event(const char *tag, uint64_t v1, uint64_t v2, const char *path = 0, int trunc = 0) {
    if (!g_host_ready) return;
    if (!trunc && g_mpr_log_lines >= 96U) return;
    ++g_mpr_log_lines;
    char lbuf[256];
    StrBuf sb;
    sb_init(sb, lbuf, sizeof(lbuf));
    sb_str(sb, tag);
    sb_str(sb, " v1=0x");
    sb_hex(sb, v1, 8);
    sb_str(sb, " v2=0x");
    sb_hex(sb, v2, 8);
    if (path && path[0]) {
        sb_str(sb, " path=");
        sb_str(sb, path);
    }
    sb_ch(sb, '\n');
    int flags = 1 | 64 | (trunc ? 512 : 1024);
    long fd = g_host.sc4(56, -100, (long)"/tmp/jiritsu/mpr_fsys.txt", flags, 0644);
    if (fd >= 0) {
        g_host.sc4(64, fd, (long)sb.buf, (long)sb.len, 0);
        g_host.sc4(57, fd, 0, 0, 0);
    }
}

static int parse_main_clip_mp4_path(const char *path,
                                    char out_sraw[128], char out_wav[128],
                                    char out_clip_name[48], char out_wav_name[48],
                                    char *out_drive, int *out_is_sd, int *out_is_rsv) {
    if (!path) return 0;
    uint32_t len = sraw_strlen(path);
    if (len < 9U || len >= 120U) return 0;
    if (path[len - 4U] != '.') return 0;
    char e1 = ascii_upper(path[len - 3U]);
    char e2 = ascii_upper(path[len - 2U]);
    char e3 = ascii_upper(path[len - 1U]);
    int is_rsv = (e1 == 'R' && e2 == 'S' && e3 == 'V') ? 1 : 0;
    int is_mp4 = (e1 == 'M' && e2 == 'P' && e3 == '4') ? 1 : 0;
    if (!is_rsv && !is_mp4) {
        return 0;
    }
    // Match ONLY main movie clips inside /CLIP/ (never /SUB/ proxy clips!)
    if (!str_contains_ci(path, "/CLIP/")) {
        return 0;
    }
    char drv = (path[1] == ':' && ascii_upper(path[0]) >= 'A' && ascii_upper(path[0]) <= 'Z')
                   ? ascii_upper(path[0])
                   : (char)g_mpr_last_drive;
    int is_sd = str_contains_ci(path, "PRIVATE") ? 1 : 0;

    uint32_t base_pos = 0U;
    for (uint32_t i = 0U; i < len; ++i) {
        if (path[i] == '/' || path[i] == '\\') base_pos = i + 1U;
    }
    uint32_t stem_len = len - 4U;
    uint32_t base_stem_len = (stem_len > base_pos) ? (stem_len - base_pos) : 0U;
    if (base_stem_len == 0U || base_stem_len > 40U) return 0;

    sraw_copy(out_sraw, path, stem_len);
    sraw_copy(out_sraw + stem_len, ".SRAW", 6U);

    sraw_copy(out_wav, path, stem_len);
    sraw_copy(out_wav + stem_len, ".WAV", 5U);

    sraw_copy(out_clip_name, path + base_pos, base_stem_len);
    sraw_copy(out_clip_name + base_stem_len, ".SRAW", 6U);

    sraw_copy(out_wav_name, path + base_pos, base_stem_len);
    sraw_copy(out_wav_name + base_stem_len, ".WAV", 5U);

    *out_drive  = drv;
    *out_is_sd  = is_sd;
    *out_is_rsv = is_rsv;
    return 1;
}

static uint64_t hook_mpr_fsys_enter_movie_rec(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                              uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    ensure_apis_resolved();
    char drv = ascii_upper((char)(a0 & 0xffU));
    if (drv >= 'A' && drv <= 'Z') g_mpr_last_drive = drv;
    g_mpr_mrec_active   = 1U;
    g_mpr_mp4_active    = 0U;
    g_mpr_stream_is_rsv = 0U;
    __sync_synchronize();
    uint64_t rc = ((FsysRaw8Fn)g_fsys.enter_movie_rec)(a0, a1, a2, a3, a4, a5, a6, a7);
    log_mpr_event("MREC_ENTER", a0 & 0xffU, rc);
    return rc;
}

static uint64_t hook_mpr_fsys_pg_enter(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                       uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    ensure_apis_resolved();
    char drv = ascii_upper((char)(a0 & 0xffU));
    if (drv >= 'A' && drv <= 'Z') g_mpr_last_drive = drv;
    g_mpr_pg_active = 1U;
    __sync_synchronize();
    uint64_t rc = ((FsysRaw8Fn)g_fsys.pg_enter)(a0, a1, a2, a3, a4, a5, a6, a7);
    log_mpr_event("PG_ENTER", a0 & 0xffU, rc);
    return rc;
}

static uint64_t hook_mpr_fsys_open(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    ensure_apis_resolved();
    uint64_t rc = ((FsysRaw8Fn)g_fsys.open_fn)(a0, a1, a2, a3, a4, a5, a6, a7);
    const char *path = (a0 > 0x10000ULL) ? (const char *)a0 : 0;
    uint64_t *fd_out = (a1 > 0x10000ULL) ? (uint64_t *)a1 : 0;
    uint32_t flags   = (uint32_t)a2;

    if (path && (str_contains_ci(path, "CLIP") || str_contains_ci(path, ".MP4") || str_contains_ci(path, ".RSV"))) {
        log_mpr_event("MPR_OPEN", flags, rc, path);
    }

    // Sony libmpr.so streams XAVC video into /CLIP/Cxxxx.RSV (flags=0x86) and opens/closes a 0-byte
    // reservation /CLIP/Cxxxx.MP4 (flags=0x0e) immediately at recording start before renaming .RSV -> .MP4 at PG_EXIT.
    // Trigger on the primary .RSV stream (or .MP4 fallback) while MovieRec/PG is active, and ignore placeholder .MP4 opens/closes!
    if ((int)rc == 0 && path && fd_out && (flags & 6U) != 0U &&
        (g_mpr_mrec_active != 0U || g_mpr_pg_active != 0U) && !g_mpr_mp4_active) {
        char sraw_p[128], wav_p[128], cname[48], wname[48];
        char drv = 'A';
        int is_sd = 1, is_rsv = 0;
        if (parse_main_clip_mp4_path(path, sraw_p, wav_p, cname, wname, &drv, &is_sd, &is_rsv)) {
            g_mpr_mp4_fd        = *fd_out;
            g_mpr_stream_is_rsv = is_rsv ? 1U : 0U;
            g_mpr_mp4_drive     = drv;
            g_mpr_mp4_is_sd     = is_sd;
            sraw_copy(g_mpr_target_sraw_path, sraw_p, sizeof(g_mpr_target_sraw_path));
            sraw_copy(g_mpr_target_wav_path,  wav_p,  sizeof(g_mpr_target_wav_path));
            sraw_copy(g_mpr_target_clip_name, cname,  sizeof(g_mpr_target_clip_name));
            sraw_copy(g_mpr_target_wav_name,  wname,  sizeof(g_mpr_target_wav_name));
            __sync_synchronize();
            g_mpr_mp4_active = 1U;

            uint32_t cur_sys = g_host.appfw_base ? *(const volatile uint32_t *)(g_host.appfw_base + 0x7f721f8ULL) : 3U;
            if (cur_sys == 3U && g_rec_mode != 0U && g_rec_state == 0U) {
                player_close();
                uint64_t pre_fd = 0ULL;
                int pre_rc = g_fsys.open_fn(g_mpr_target_sraw_path, &pre_fd, 6);
                log_mpr_event("PREOPEN_SRAW", (uint64_t)(uint32_t)pre_rc, (uint32_t)pre_fd, g_mpr_target_sraw_path);
                if (pre_rc == 0) {
                    g_mpr_preopened_fd     = pre_fd;
                    g_mpr_has_preopened_fd = 1U;
                    __sync_synchronize();
                } else {
                    g_mpr_preopened_fd     = 0ULL;
                    g_mpr_has_preopened_fd = 0U;
                }
                int st_rc = request_start(g_rec_mode, 1);
                if (st_rc != 0 && __sync_bool_compare_and_swap(&g_mpr_has_preopened_fd, 1U, 0U)) {
                    g_fsys.close_fn(pre_fd);
                    if (g_fsys.remove_fn) g_fsys.remove_fn(g_mpr_target_sraw_path);
                    g_mpr_preopened_fd = 0ULL;
                }
            }
        }
    }
    return rc;
}

static uint64_t hook_mpr_fsys_pg_exit(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                      uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    ensure_apis_resolved();
    g_mpr_mp4_active = 0U;
    __sync_synchronize();
    if (is_recording_simultaneous()) {
        request_stop();
        uint64_t dl = now_ns() + 2800000000ULL;
        while (g_rec_state != 0U && g_sraw_pg_stream_drained == 0U && now_ns() < dl) {
            sleep_us(2000U);
        }
    }
    uint64_t rc = ((FsysRaw8Fn)g_fsys.pg_exit)(a0, a1, a2, a3, a4, a5, a6, a7);
    g_mpr_pg_active = 0U;
    __sync_synchronize();
    log_mpr_event("PG_EXIT", a0 & 0xffU, rc);
    return rc;
}

static uint64_t hook_mpr_fsys_close(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    ensure_apis_resolved();
    int was_target_stream = (g_mpr_mp4_active != 0U && a0 == g_mpr_mp4_fd) ? 1 : 0;
    // Never abort simultaneous SRAW while VPG streaming (g_mpr_pg_active) is still active:
    // libmpr.so closes placeholder .MP4 FDs at take start and calls Fsys_PGExit at actual take end.
    if (was_target_stream && g_mpr_pg_active == 0U) {
        g_mpr_mp4_active = 0U;
        __sync_synchronize();
        if (is_recording_simultaneous()) {
            request_stop();
        }
    }
    uint64_t rc = ((FsysRaw8Fn)g_fsys.close_fn)(a0, a1, a2, a3, a4, a5, a6, a7);
    if (was_target_stream) {
        log_mpr_event(g_mpr_stream_is_rsv ? "CLOSE_RSV" : "CLOSE_MP4", (uint32_t)a0, rc);
    }
    return rc;
}

static void stamp_sraw_from_companion_media(const char *sraw_path);

static uint64_t hook_mpr_fsys_exit_movie_rec(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7) {
    ensure_apis_resolved();
    char saved_sraw_path[128];
    sraw_zero(saved_sraw_path, sizeof(saved_sraw_path));
    if (g_mpr_target_sraw_path[0]) {
        sraw_copy(saved_sraw_path, g_mpr_target_sraw_path, sizeof(saved_sraw_path));
    }
    g_mpr_mp4_active = 0U;
    g_mpr_pg_active  = 0U;
    __sync_synchronize();
    if (is_recording_simultaneous()) {
        request_stop();
        uint64_t dl = now_ns() + 2800000000ULL;
        while (g_rec_state != 0U && g_sraw_file_closed == 0U && now_ns() < dl) {
            sleep_us(2000U);
        }
    }
    uint64_t rc = ((FsysRaw8Fn)g_fsys.exit_movie_rec)(a0, a1, a2, a3, a4, a5, a6, a7);
    g_mpr_mrec_active = 0U;
    __sync_synchronize();
    if (saved_sraw_path[0] && g_rec_state == 0U && g_sraw_file_closed != 0U) {
        stamp_sraw_from_companion_media(saved_sraw_path);
        g_mpr_target_sraw_path[0] = 0;
    }
    log_mpr_event("MREC_EXIT", a0 & 0xffU, rc);
    return rc;
}

static void install_mpr_fsys_hooks(void) {
    if (!g_host_ready || !g_host.mpr_base) return;
    ensure_apis_resolved();
    if (!g_fsys.ok) return;

    uint64_t mpr = g_host.mpr_base;
    // A7S III FW 5.01 libmpr.so .got.plt slots (0x00304300 .. 0x00306788, outside PT_GNU_RELRO)
    uint64_t page0 = (mpr + 0x00304000ULL) & ~0xfffULL;
    g_host.sc4(226 /* mprotect */, (long)page0, 0x3000, 3 /* PROT_READ|PROT_WRITE */, 0);

    volatile uint64_t *slot_pg_exit   = (volatile uint64_t *)(mpr + 0x00304300ULL);
    volatile uint64_t *slot_mrec_ent  = (volatile uint64_t *)(mpr + 0x00304310ULL);
    volatile uint64_t *slot_open      = (volatile uint64_t *)(mpr + 0x00304e80ULL);
    volatile uint64_t *slot_close     = (volatile uint64_t *)(mpr + 0x00305860ULL);
    volatile uint64_t *slot_pg_enter  = (volatile uint64_t *)(mpr + 0x003062a8ULL);
    volatile uint64_t *slot_mrec_exit = (volatile uint64_t *)(mpr + 0x00306788ULL);

    if (*slot_open < 0x100000ULL || *slot_pg_enter < 0x100000ULL) return;

    uint64_t prev_open = *slot_open;
    uint64_t prev_pge  = *slot_pg_enter;

    *slot_pg_exit   = (uint64_t)&hook_mpr_fsys_pg_exit;
    *slot_mrec_ent  = (uint64_t)&hook_mpr_fsys_enter_movie_rec;
    *slot_open      = (uint64_t)&hook_mpr_fsys_open;
    *slot_close     = (uint64_t)&hook_mpr_fsys_close;
    *slot_pg_enter  = (uint64_t)&hook_mpr_fsys_pg_enter;
    *slot_mrec_exit = (uint64_t)&hook_mpr_fsys_exit_movie_rec;
    __sync_synchronize();

    if (!g_mpr_hooks_installed) {
        g_mpr_hooks_installed = 1U;
        log_mpr_event("HOOKS_OK", (uint32_t)prev_open, (uint32_t)prev_pge, 0, 1);
    }
}

static void cleanup_aborted_sim_preopen(void) {
    if (__sync_bool_compare_and_swap(&g_mpr_has_preopened_fd, 1U, 0U)) {
        uint64_t fd = g_mpr_preopened_fd;
        g_mpr_preopened_fd = 0ULL;
        if (g_fsys.ok && g_fsys.close_fn) g_fsys.close_fn(fd);
        if (g_fsys.ok && g_fsys.remove_fn && g_mpr_target_sraw_path[0]) {
            g_fsys.remove_fn(g_mpr_target_sraw_path);
        }
    }
    g_sraw_pg_stream_drained = 1U;
    g_sraw_file_closed       = 1U;
    __sync_synchronize();
}

static inline int is_lt_raw_fmt(uint32_t fmt) {
    return (fmt == 4U || fmt == 5U || fmt == 7U) ? 1 : 0;
}
static volatile uint32_t g_frames_written = 0U;
static volatile uint32_t g_ring_drops     = 0U;
static volatile uint32_t g_tear_drops     = 0U;
static volatile uint32_t g_live_mbs_x10   = 0U;
static volatile uint64_t g_rec_start_ns   = 0ULL;
static volatile uint32_t g_active_w       = 0U;
static volatile uint32_t g_active_h       = 0U;
static volatile uint32_t g_audio_live     = 0U;
static volatile uint32_t g_hud_blink      = 1U;
static volatile char     g_active_drive   = 'A';
static char              g_last_clip[64]  = {0};
static char              g_hud_line[64]   = {0};

// Live camera exposure / color metadata updated by VDF/PID hooks & read from appFw BSS
static volatile uint32_t g_live_iso_hint       = 0U;
static volatile uint32_t g_live_shut_num_hint  = 0U;
static volatile uint32_t g_live_shut_den_hint  = 0U;
static volatile uint32_t g_live_shut_ang_mdeg  = 0U;
static volatile uint32_t g_live_wb_kelvin_hint = 0U;

struct LiveCamMeta {
    uint32_t iso;
    uint32_t shutter_num;
    uint32_t shutter_den;
    uint32_t shutter_ang_mdeg; // e.g. 180000 for 180.0 deg, 0 when Shutter Speed mode
    uint32_t wb_kelvin;
    uint32_t log_mode;         // 0=Off/PP, 1=Flexible ISO, 2=Cine EI Quick, 3=Cine EI
    int      is_slog3;
    int      explicit_wb;      // 1 = explicit/hardware WB Kelvin known, 0 = fallback 5500K
    int      explicit_shutter; // 1 = explicit/hardware shutter known, 0 = fallback 1/(2*fps)
    int      has_ext_meta;     // 1 = extended SRAWEXT1 camera/lens metadata populated
    uint32_t base_iso;
    uint32_t exposure_index;
    uint32_t f_number_x100;
    uint32_t focal_length_x100;
    uint32_t focal_length_35mm_x100;
    uint32_t focus_distance_mm;
    int16_t  wb_tint_gm;
    int16_t  wb_shift_ab;
    int16_t  exp_comp_x100;
    uint8_t  wb_mode;
    uint8_t  ae_mode;
    uint8_t  ibis_mode;
    uint8_t  picture_profile;
    uint16_t isp_wb_r_q12;
    uint16_t isp_wb_g_q12;
    uint16_t isp_wb_b_q12;
    char     lens_model[64];
    char     gamma_equation[32];
    char     color_primaries[32];
    char     camera_serial[32];
};

struct ImuSample32 {
    uint64_t timestamp_ns;
    float    gx;
    float    gy;
    float    gz;
    float    ax;
    float    ay;
    float    az;
};

static inline uint32_t gcd_u32(uint32_t a, uint32_t b) {
    while (b != 0U) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a ? a : 1U;
}

static inline void notify_live_iso(uint32_t iso) {
    if (iso >= 40U && iso <= 512000U) {
        g_live_iso_hint = iso;
    }
}

static inline void notify_live_shutter(uint32_t num, uint32_t den, uint32_t ang_mdeg) {
    if (num > 0U && den > 0U) {
        uint32_t g = gcd_u32(num, den);
        g_live_shut_num_hint = num / g;
        g_live_shut_den_hint = den / g;
    }
    g_live_shut_ang_mdeg = ang_mdeg;
}

static inline void notify_live_wb_kelvin(uint32_t kelvin) {
    if (kelvin >= 2000U && kelvin <= 15000U) {
        g_live_wb_kelvin_hint = kelvin;
    } else if (kelvin >= 20U && kelvin <= 150U) {
        g_live_wb_kelvin_hint = kelvin * 100U;
    }
}

// Query exact configured Base Recording FPS from appFw.so BSS on A7S III FW 5.01
// (handles XAVC HS 4K, XAVC S 4K, XAVC S HD, XAVC S-I 4K/HD/DCI 4K 24.00p, and S&Q Rec Frame Rate)
static int query_live_camera_fps(uint32_t *out_num, uint32_t *out_den, int *out_is_sq) {
    if (out_is_sq) *out_is_sq = 0;
    uint64_t ab = g_host.appfw_base;
    if (!ab) return 0;

    uint32_t cur_exp = *(const volatile uint32_t *)(ab + 0x7f99b78ULL);
    int is_sq = (cur_exp <= 28U && ((0x103e0000U >> cur_exp) & 1U) != 0U) ? 1 : 0;
    if (out_is_sq) *out_is_sq = is_sq;

    uint32_t fps_idx = 0xffffffffU;
    if (is_sq) {
        fps_idx = *(const volatile uint32_t *)(ab + 0x7f82608ULL);
    } else {
        uint32_t file_fmt = *(const volatile uint32_t *)(ab + 0x7f81c18ULL);
        if (file_fmt < 5U || file_fmt > 11U) {
            file_fmt = *(const volatile uint32_t *)(ab + 0x7f81c10ULL);
        }
        uint64_t fps_off = 0ULL;
        switch (file_fmt) {
            case 5U:  fps_off = 0x7f81c60ULL; break; // XAVC HS 4K
            case 6U:  fps_off = 0x7f81c88ULL; break; // XAVC S 4K
            case 7U:  fps_off = 0x7f81cb0ULL; break; // XAVC S HD
            case 8U:  fps_off = 0x7f81cd8ULL; break; // XAVC S-I 4K
            case 9U:  fps_off = 0x7f81d00ULL; break; // XAVC S-I HD
            case 10U: fps_off = 0x7f81d28ULL; break; // XAVC S-I DCI 4K
            case 11U: fps_off = 0x7f81d50ULL; break;
            default:  break;
        }
        if (fps_off != 0ULL) {
            fps_idx = *(const volatile uint32_t *)(ab + fps_off);
        }
    }

    static const uint32_t kFpsNum[8] = {
        60000U, 50U, 30000U, 25U, 24000U, 120000U, 100U, 24U
    };
    static const uint32_t kFpsDen[8] = {
        1001U,  1U,  1001U,  1U,  1001U,  1001U,   1U,   1U
    };
    if (fps_idx <= 7U) {
        *out_num = kFpsNum[fps_idx];
        *out_den = kFpsDen[fps_idx];
        return 1;
    }
    return 0;
}

static inline uint32_t infer_a7s3_dual_base_iso(uint32_t hw_iso, int is_slog3, uint32_t log_mode) {
    if (log_mode == 2U || log_mode == 3U) {
        return (hw_iso >= 6400U) ? 12800U : 800U;
    }
    if (is_slog3 || log_mode == 1U) {
        return (hw_iso >= 16000U) ? 16000U : 800U;
    }
    return (hw_iso >= 12800U) ? 12800U : 640U;
}

static LiveCamMeta query_live_camera_meta(uint32_t fps_num, uint32_t fps_den) {
    LiveCamMeta m;
    sraw_zero(&m, sizeof(m));
    m.iso              = 800U;
    m.base_iso         = 800U;
    m.exposure_index   = 800U;
    m.shutter_num      = 1U;
    m.shutter_den      = ((fps_num / (fps_den ? fps_den : 1U)) * 2U);
    if (m.shutter_den == 0U) m.shutter_den = 50U;
    m.shutter_ang_mdeg = 0U;
    m.wb_kelvin        = 5500U;
    m.log_mode         = 0U;
    m.is_slog3         = 0;
    m.explicit_wb      = 0;
    m.explicit_shutter = 0;
    m.has_ext_meta     = 1;
    m.ibis_mode        = 0xFFU;
    m.picture_profile  = 0xFFU;

    uint64_t ab = g_host.appfw_base;
    if (ab) {
        uint32_t lm = *(const volatile uint32_t *)(ab + 0x7f834b0ULL);
        if (lm <= 3U) {
            m.log_mode = lm;
            m.is_slog3 = (lm != 0U) ? 1 : 0;
        }
        if (m.is_slog3) {
            sraw_copy(m.gamma_equation,  "s-log3-cine",   12U);
            sraw_copy(m.color_primaries, "s-gamut3-cine", 14U);
        }

        // 1. ISO / Base ISO / Cine EI resolution
        static const uint32_t kEiTbl[26] = {
            800, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600, 2000, 2500,
            3200, 4000, 5000, 6400, 8000, 10000, 12800, 16000, 20000, 25600, 32000, 40000, 51200
        };
        uint32_t act_iso  = *(const volatile uint32_t *)(ab + 0x7f82680ULL);
        uint32_t iso_hint = g_live_iso_hint;
        uint32_t hw_iso   = (iso_hint >= 40U && iso_hint <= 512000U) ? iso_hint
                          : ((act_iso >= 40U && act_iso <= 512000U) ? act_iso : (m.is_slog3 ? 800U : 640U));
        if (lm == 2U) {
            uint32_t idx = *(const volatile uint32_t *)(ab + 0x7f85160ULL);
            uint32_t ei  = (idx >= 1U && idx <= 25U) ? kEiTbl[idx] : hw_iso;
            uint32_t b_iso = (ei >= 12800U || hw_iso >= 6400U) ? 12800U : 800U;
            m.iso            = b_iso;
            m.base_iso       = b_iso;
            m.exposure_index = ei;
        } else if (lm == 3U) {
            uint32_t hi  = (hw_iso >= 6400U) ? 1U : 0U;
            uint32_t idx = *(const volatile uint32_t *)(ab + (hi ? 0x7f851d0ULL : 0x7f85198ULL));
            uint32_t b_iso = hi ? 12800U : 800U;
            uint32_t ei    = (idx >= 1U && idx <= 25U) ? kEiTbl[idx] : b_iso;
            m.iso            = b_iso;
            m.base_iso       = b_iso;
            m.exposure_index = ei;
        } else {
            m.iso            = hw_iso;
            m.exposure_index = hw_iso;
            m.base_iso       = infer_a7s3_dual_base_iso(hw_iso, m.is_slog3, lm);
        }

        // 2. Shutter Angle / Shutter Speed resolution
        uint32_t sm  = *(const volatile uint32_t *)(ab + 0x7f84f10ULL);
        uint32_t ang = *(const volatile uint32_t *)(ab + 0x7f84f98ULL);
        if (sm == 1U) {
            static const uint32_t kAngleX1000[19] = {
                360000, 300000, 270000, 240000, 216000, 210000, 180000, 172800,
                150000, 144000, 120000,  90000,  86400,  72000,  45000,  30000,
                 22500,  11250,   5600
            };
            if (ang >= 10U && ang <= 28U) {
                uint32_t ax = kAngleX1000[ang - 10U];
                m.shutter_ang_mdeg = ax;
                uint64_t num = (uint64_t)(fps_den ? fps_den : 1U) * (uint64_t)ax;
                uint64_t den = (uint64_t)(fps_num ? fps_num : 25U) * 360000ULL;
                if (num > 0ULL && den > 0ULL) {
                    uint32_t sh_den = (uint32_t)((den + num / 2ULL) / num);
                    if (sh_den >= 1U) {
                        m.shutter_num      = 1U;
                        m.shutter_den      = sh_den;
                        m.explicit_shutter = 1;
                    }
                }
            }
        } else if (g_live_shut_num_hint > 0U && g_live_shut_den_hint > 0U) {
            m.shutter_num      = g_live_shut_num_hint;
            m.shutter_den      = g_live_shut_den_hint;
            m.shutter_ang_mdeg = g_live_shut_ang_mdeg;
            m.explicit_shutter = 1;
        }

        // 3. White Balance Kelvin resolution
        uint32_t k_cand = g_live_wb_kelvin_hint;
        uint32_t ct_fine = *(const volatile uint32_t *)(ab + 0x7f979f8ULL);
        uint32_t ct_mov  = *(const volatile uint32_t *)(ab + 0x7f70788ULL);
        uint32_t ct_act  = *(const volatile uint32_t *)(ab + 0x7f70708ULL);
        uint32_t wb_mode = *(const volatile uint32_t *)(ab + 0x7f7d358ULL);
        m.wb_mode = (wb_mode <= 32U) ? (uint8_t)wb_mode : 0U;
        auto decode_kelvin = [](uint32_t v) -> uint32_t {
            if (v >= 2000U && v <= 12000U) return v;
            if (v >= 20U && v <= 120U) return v * 100U;
            return 0U;
        };
        uint32_t k_prop = decode_kelvin(ct_fine);
        if (!k_prop) k_prop = decode_kelvin(ct_mov);
        if (!k_prop) k_prop = decode_kelvin(ct_act);

        // Sony WB preset mode mapping when not using explicit C.Temp/Filter (wb_mode == 0 is AWB)
        if (k_cand >= 2000U && k_cand <= 12000U) {
            m.wb_kelvin   = k_cand;
            m.explicit_wb = 1;
        } else if (wb_mode == 1U) {
            m.wb_kelvin   = 5500U; // Daylight
            m.explicit_wb = 1;
        } else if (wb_mode == 2U) {
            m.wb_kelvin   = 7500U; // Shade
            m.explicit_wb = 1;
        } else if (wb_mode == 3U) {
            m.wb_kelvin   = 6500U; // Cloudy
            m.explicit_wb = 1;
        } else if (wb_mode == 4U) {
            m.wb_kelvin   = 3200U; // Incandescent / Tungsten
            m.explicit_wb = 1;
        } else if (wb_mode == 5U) {
            m.wb_kelvin   = 3000U; // Fluor Warm White
            m.explicit_wb = 1;
        } else if (wb_mode == 6U) {
            m.wb_kelvin   = 4200U; // Fluor Cool White
            m.explicit_wb = 1;
        } else if (wb_mode == 7U) {
            m.wb_kelvin   = 5000U; // Fluor Day White
            m.explicit_wb = 1;
        } else if (wb_mode == 8U) {
            m.wb_kelvin   = 6500U; // Fluor Daylight
            m.explicit_wb = 1;
        } else if (wb_mode != 0U && k_prop >= 2000U && k_prop <= 12000U) {
            m.wb_kelvin   = k_prop;
            m.explicit_wb = 1;
        }
    }
    return m;
}

static void write_status_file(const char *text, uint32_t len) {
    if (!g_host_ready) return;
    static const char *const kPaths[2] = {
        "/tmp_wbshd/sraw-status.txt",
        "/tmp/jiritsu/sraw-status.txt"
    };
    for (int i = 0; i < 2; ++i) {
        long fd = g_host.sc4(56, -100, (long)kPaths[i], 1 | 64 | 512, 0644);
        if (fd >= 0) {
            g_host.sc4(64, fd, (long)text, (long)len, 0);
            g_host.sc4(82, fd, 0, 0, 0);
            g_host.sc4(57, fd, 0, 0, 0);
        }
    }
}

static void write_player_status_file(const char *text, uint32_t len) {
    if (!g_host_ready) return;
    static const char *const kPaths[2] = {
        "/tmp_wbshd/sraw-player.txt",
        "/tmp/jiritsu/sraw-player.txt"
    };
    for (int i = 0; i < 2; ++i) {
        long fd = g_host.sc4(56, -100, (long)kPaths[i], 1 | 64 | 512, 0644);
        if (fd >= 0) {
            g_host.sc4(64, fd, (long)text, (long)len, 0);
            g_host.sc4(82, fd, 0, 0, 0);
            g_host.sc4(57, fd, 0, 0, 0);
        }
    }
}

static inline int fast_cp_read(long dma_fd, int use_direct_pcidma, uint64_t cp_src, uint64_t ap_dst, uint32_t size) {
    if (use_direct_pcidma && dma_fd >= 0) {
        if (pcidma_read_locked(dma_fd, cp_src, ap_dst, size) == 0) return 0;
    }
    if (g_sen_dma_transfer) {
        spin_lock(&g_pcidma_lock);
        int rc = g_sen_dma_transfer(0, cp_src, ap_dst, size);
        spin_unlock(&g_pcidma_lock);
        return (rc == 0) ? 0 : -3;
    }
    return -4;
}
static inline uint64_t normalize_cp_dma_addr(uint64_t a64) {
    if (a64 >= 0x800000000ULL && a64 < 0x840000000ULL) {
        return a64 - 0x800000000ULL;
    }
    if (a64 >= 0x500000000ULL && a64 < 0x580000000ULL) {
        return 0x80000000ULL + (a64 - 0x500000000ULL);
    }
    return a64;
}

struct RingProbeInfo {
    int      ok;
    int      use_direct_pcidma;
    uint32_t bank_va;
    uint64_t raw_slot0;
    uint64_t raw_slot1;
    uint64_t dma_slot0;
    uint64_t dma_slot1;
    uint32_t cap_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t active_w;
    uint32_t active_h;
    uint32_t frame_bytes;
    uint32_t raw_fmt;
    uint32_t drives_mask;
    int32_t  slot_ids[6];
    uint64_t slot_addrs[6];
    uint32_t slot_caps[6];
    uint8_t  sample32[32];
};

static void infer_geometry(uint32_t cap_bytes, int og_active,
                           uint32_t *out_w, uint32_t *out_h,
                           uint32_t *out_aw, uint32_t *out_ah,
                           uint32_t *out_fbytes) {
    // IMX510 12 MP full-frame RDC6 (1 byte/pixel, 128 B = 64x2 tile; DMM pool cap on A7S III = 25 MiB):
    //   Open Gate 3:2 : 4288 x 2848 (active 4240 x 2832) = 12,212,224 B
    //   Stock 16:9 4K : 4288 x 2408 (active 4240 x 2392) = 10,325,504 B
    uint32_t w = 4288U, h = 2848U, aw = 4240U, ah = 2832U;
    if (cap_bytes >= 12212224U && (og_active || cap_bytes == 12212224U)) {
        w = 4288U; h = 2848U; aw = 4240U; ah = 2832U;
    } else if (cap_bytes >= 10325504U && (!og_active || cap_bytes < 12212224U)) {
        w = 4288U;
        h = (cap_bytes >= 12212224U) ? 2408U : ((cap_bytes / 4288U) & ~1U);
        if (h > 2848U) h = 2408U;
        if (h == 2408U) { aw = 4240U; ah = 2392U; }
        else { aw = 4240U; ah = (h > 16U) ? (h - 16U) : h; }
    } else if (cap_bytes >= 4000000U && (cap_bytes % 4288U) == 0U) {
        w = 4288U; h = (cap_bytes / 4288U) & ~1U;
        aw = 4240U; ah = (h > 16U) ? (h - 16U) : h;
    } else if (cap_bytes >= 4000000U && (cap_bytes % 3840U) == 0U) {
        w = 3840U; h = (cap_bytes / 3840U) & ~1U;
        aw = 3840U; ah = (h > 16U) ? (h - 16U) : h;
    } else if (cap_bytes >= 3000000U && (cap_bytes % 2816U) == 0U) {
        w = 2816U; h = (cap_bytes / 2816U) & ~1U;
        aw = 2768U; ah = (h > 16U) ? (h - 16U) : h;
    } else if (cap_bytes > 0U) {
        w = 4288U;
        h = (cap_bytes / 4288U) & ~1U;
        if (h < 1080U) { w = 2816U; h = (cap_bytes / 2816U) & ~1U; aw = 2768U; }
        else { aw = 4240U; }
        ah = (h > 16U) ? (h - 16U) : h;
    }
    uint32_t fb = w * h;
    if (cap_bytes > 0U && fb > cap_bytes) fb = cap_bytes & ~127U;
    *out_w = w;
    *out_h = h;
    *out_aw = aw;
    *out_ah = ah;
    *out_fbytes = fb;
}

static int probe_cp_ring_slots(long dma_fd, uint64_t probe_pa, uint8_t *probe_va,
                               int og_active, RingProbeInfo *out) {
    sraw_zero(out, sizeof(*out));
    ensure_apis_resolved();
    if (g_fsys.ok && g_fsys.get_drives) {
        out->drives_mask = g_fsys.get_drives();
    }
    // Scan A7S III FW 5.01 CAMLV 136-byte ring banks (0x0119a208 + bank * 0x1fe0, bank 1,2,3,0)
    static const uint32_t kRingBanks[4] = {
        0x0119c1e8U, // Bank 1: CAMLV primary 12-bit RDC6 Bayer ping-pong ring
        0x0119e1c8U, // Bank 2: CAMLV secondary ring
        0x011a01a8U, // Bank 3: CAMLV auxiliary ring
        0x0119a208U  // Bank 0
    };
    int found = 0;
    int read_any_bank = 0;
    for (uint32_t bi = 0U; bi < 4U; ++bi) {
        uint32_t bva = kRingBanks[bi];
        g_host.inv_dcache(probe_va, kCpRingSlotsReadLen);
        if (g_host.sen_control_cache_cp(0, bva, kCpRingSlotsReadLen) != 0) continue;
        if (pcidma_read_locked(dma_fd, bva, probe_pa, kCpRingSlotsReadLen) != 0) continue;
        g_host.inv_dcache(probe_va, kCpRingSlotsReadLen);
        read_any_bank = 1;
        out->bank_va = bva;

        for (uint32_t i = 0; i < kCpRingSlotCount; ++i) {
            const uint8_t *sp = probe_va + (uint64_t)i * kCpRingSlotStride;
            int32_t sid = (int32_t)get_u32_le(sp + 0x00U);
            uint64_t addr = get_u64_le(sp + 0x10U);
            uint32_t cap  = get_u32_le(sp + 0x18U);
            if (bi == 0U || found == 0) {
                out->slot_ids[i]   = sid;
                out->slot_addrs[i] = addr;
                out->slot_caps[i]  = cap;
            }
            if (sid == -1 || addr == 0ULL || cap < (1920U * 1080U)) continue;
            if (found == 0) {
                out->raw_slot0 = addr;
                out->cap_bytes = cap;
                found = 1;
            } else if (addr != out->raw_slot0) {
                out->raw_slot1 = addr;
                found = 2;
            }
        }
        if (found > 0 && out->raw_slot0 != 0ULL) {
            // Re-populate slot_ids/addrs/caps strictly from the matched bank
            for (uint32_t i = 0; i < kCpRingSlotCount; ++i) {
                const uint8_t *sp = probe_va + (uint64_t)i * kCpRingSlotStride;
                out->slot_ids[i]   = (int32_t)get_u32_le(sp + 0x00U);
                out->slot_addrs[i] = get_u64_le(sp + 0x10U);
                out->slot_caps[i]  = get_u32_le(sp + 0x18U);
            }
            break;
        }
    }
    // Fallback 1: SyncRawOut 2 x 80-byte DmmMemHandle mirror @ 0x011a3140
    if (found == 0 || out->raw_slot0 == 0ULL) {
        const uint32_t sync_va = 0x011a3140U;
        g_host.inv_dcache(probe_va, 192U);
        if (g_host.sen_control_cache_cp(0, sync_va, 192U) == 0 &&
            pcidma_read_locked(dma_fd, sync_va, probe_pa, 192U) == 0) {
            g_host.inv_dcache(probe_va, 192U);
            read_any_bank = 1;
            for (uint32_t i = 0; i < 2U; ++i) {
                const uint8_t *sp = probe_va + (uint64_t)i * 0x50ULL;
                int32_t sid   = (int32_t)get_u32_le(sp + 0x00U);
                uint64_t addr = get_u64_le(sp + 0x10U);
                uint32_t cap  = get_u32_le(sp + 0x18U);
                if (sid == -1 || addr == 0ULL || cap < (1920U * 1080U)) continue;
                if (found == 0) {
                    out->bank_va   = sync_va;
                    out->raw_slot0 = addr;
                    out->cap_bytes = cap;
                    out->slot_ids[0]   = sid;
                    out->slot_addrs[0] = addr;
                    out->slot_caps[0]  = cap;
                    found = 1;
                } else if (addr != out->raw_slot0) {
                    out->raw_slot1     = addr;
                    out->slot_ids[1]   = sid;
                    out->slot_addrs[1] = addr;
                    out->slot_caps[1]  = cap;
                    found = 2;
                }
            }
        }
    }
    // Fallback 2: Active CAMLV [r4 + 0x3d0] DmmMemHandle @ 0x011a4418 / 0x011ae9b8 (sampled across VSYNC)
    if (found == 0 || out->raw_slot0 == 0ULL) {
        static const uint32_t kActiveHandles[2] = { 0x011a4418U, 0x011ae9b8U };
        for (uint32_t hi = 0U; hi < 2U && found == 0; ++hi) {
            uint32_t hva = kActiveHandles[hi];
            for (uint32_t poll = 0U; poll < 6U && found < 2; ++poll) {
                if (poll > 0U) sleep_us(9000U);
                g_host.inv_dcache(probe_va, 128U);
                if (g_host.sen_control_cache_cp(0, hva, 128U) != 0 ||
                    pcidma_read_locked(dma_fd, hva, probe_pa, 128U) != 0) break;
                g_host.inv_dcache(probe_va, 128U);
                read_any_bank = 1;
                int32_t sid   = (int32_t)get_u32_le(probe_va + 0x00U);
                uint64_t addr = get_u64_le(probe_va + 0x10U);
                uint32_t cap  = get_u32_le(probe_va + 0x18U);
                if (sid == -1 || addr == 0ULL || cap < (1920U * 1080U)) break;
                if (found == 0) {
                    out->bank_va       = hva;
                    out->raw_slot0     = addr;
                    out->cap_bytes     = cap;
                    out->slot_ids[0]   = sid;
                    out->slot_addrs[0] = addr;
                    out->slot_caps[0]  = cap;
                    found = 1;
                } else if (addr != out->raw_slot0) {
                    out->raw_slot1     = addr;
                    out->slot_ids[1]   = sid;
                    out->slot_addrs[1] = addr;
                    out->slot_caps[1]  = cap;
                    found = 2;
                }
            }
        }
    }
    if (!read_any_bank) return -1;
    if (found == 0 || out->raw_slot0 == 0ULL) return -3;

    // Test direct 64-bit /dev/pcidma first, then normalized 32-bit, then libsencore sen_dma_transfer
    uint64_t cand0_norm = normalize_cp_dma_addr(out->raw_slot0);
    g_host.inv_dcache(probe_va, kProbeBytes);
    if ((out->raw_slot0 < 0xf0000000ULL || out->raw_slot0 > 0xffffffffULL) &&
        pcidma_read_locked(dma_fd, out->raw_slot0, probe_pa, kProbeBytes) == 0) {
        g_host.inv_dcache(probe_va, kProbeBytes);
        out->use_direct_pcidma = 1;
        out->dma_slot0 = out->raw_slot0;
        out->dma_slot1 = out->raw_slot1;
    } else if (cand0_norm < 0xf0000000ULL &&
               pcidma_read_locked(dma_fd, cand0_norm, probe_pa, kProbeBytes) == 0) {
        g_host.inv_dcache(probe_va, kProbeBytes);
        out->use_direct_pcidma = 1;
        out->dma_slot0 = cand0_norm;
        out->dma_slot1 = out->raw_slot1 ? normalize_cp_dma_addr(out->raw_slot1) : 0ULL;
    } else if (g_sen_dma_transfer &&
               fast_cp_read(dma_fd, 0, out->raw_slot0, probe_pa, kProbeBytes) == 0) {
        g_host.inv_dcache(probe_va, kProbeBytes);
        out->use_direct_pcidma = 0;
        out->dma_slot0 = out->raw_slot0;
        out->dma_slot1 = out->raw_slot1;
    } else if (g_sen_dma_transfer &&
               fast_cp_read(dma_fd, 0, cand0_norm, probe_pa, kProbeBytes) == 0) {
        g_host.inv_dcache(probe_va, kProbeBytes);
        out->use_direct_pcidma = 0;
        out->dma_slot0 = cand0_norm;
        out->dma_slot1 = out->raw_slot1 ? normalize_cp_dma_addr(out->raw_slot1) : 0ULL;
    } else {
        return -4;
    }
    sraw_copy(out->sample32, probe_va, 32U);
    out->raw_fmt = 6U; // Sony BIONZ XR RDC6 12-bit compressed Bayer
    infer_geometry(out->cap_bytes, og_active, &out->width, &out->height,
                   &out->active_w, &out->active_h, &out->frame_bytes);
    out->ok = 1;
    return 0;
}

static int get_drive_slot0(char drive);

static void run_diagnostic_probe(int og_active) {
    if (!g_host_ready) return;
    uint64_t dmm_pa = 0;
    uint8_t *dmm_va = 0;
    uint32_t dmm_sz = 0;
    char buf[4096];
    StrBuf sb;
    sb_init(sb, buf, sizeof(buf));

    int drc = shared_dmm_acquire(&dmm_pa, &dmm_va, &dmm_sz);
    if (drc != 0) {
        sb_str(sb, "PROBE=ERR_DMM rc=");
        sb_u64(sb, (uint64_t)(uint32_t)(-drc));
        sb_ch(sb, '\n');
        write_status_file(sb.buf, (uint32_t)sb.len);
        return;
    }
    long dma_fd = g_host.sc4(56, -100, (long)"/dev/pcidma", 2, 0);
    RingProbeInfo info;
    int prc = probe_cp_ring_slots(dma_fd, dmm_pa + kDmmProbeOffset, dmm_va + kDmmProbeOffset, og_active, &info);

    uint32_t cur_sys = g_host.appfw_base ? *(volatile uint32_t *)(g_host.appfw_base + 0x7f721f8) : 99U;
    if (prc != 0) {
        sb_str(sb, "PROBE=ERR_RING rc=");
        sb_u64(sb, (uint64_t)(uint32_t)(-prc));
        sb_str(sb, " sys=");
        sb_u64(sb, cur_sys);
        sb_str(sb, " dmm_sz=");
        sb_u64(sb, dmm_sz);
        sb_str(sb, " drives=0x");
        sb_hex(sb, info.drives_mask, 8);
        sb_str(sb, " raw0=0x");
        sb_hex(sb, info.raw_slot0, 10);
        sb_str(sb, " raw1=0x");
        sb_hex(sb, info.raw_slot1, 10);
        sb_str(sb, " cap=");
        sb_u64(sb, info.cap_bytes);
        sb_ch(sb, '\n');
        for (uint32_t i = 0; i < kCpRingSlotCount; ++i) {
            sb_str(sb, "S"); sb_u64(sb, (uint64_t)i);
            sb_str(sb, ":id="); sb_u64(sb, (uint64_t)(uint32_t)info.slot_ids[i]);
            sb_str(sb, ",a=0x"); sb_hex(sb, info.slot_addrs[i], 10);
            sb_str(sb, ",c="); sb_u64(sb, info.slot_caps[i]);
            sb_ch(sb, '\n');
        }
        if (g_host.mpr_base) {
            const volatile uint8_t *ms = (const volatile uint8_t *)(g_host.mpr_base + 0x37b1a0ULL);
            sb_str(sb, "MSID:");
            for (int s = 0; s < 4; ++s) {
                uint8_t ch = ms[s * 128];
                sb_u64(sb, (uint64_t)s);
                sb_ch(sb, '=');
                sb_ch(sb, (ch >= 32U && ch < 127U) ? (char)ch : '.');
                if (s < 3) sb_ch(sb, ',');
            }
            sb_ch(sb, '\n');
            for (int di = 0; di < 26; ++di) {
                if (info.drives_mask & (1U << di)) {
                    char dl = (char)('A' + di);
                    int sl = get_drive_slot0(dl);
                    sb_str(sb, "DRV:"); sb_ch(sb, dl);
                    sb_str(sb, "=slot"); sb_u64(sb, (uint64_t)(uint32_t)(sl + 1));
                    sb_ch(sb, '\n');
                }
            }
        }
        if (dma_fd >= 0) g_host.sc4(57, dma_fd, 0, 0, 0);
        shared_dmm_release();
        write_status_file(sb.buf, (uint32_t)sb.len);
        return;
    }
    if (dma_fd >= 0) g_host.sc4(57, dma_fd, 0, 0, 0);
    shared_dmm_release();
    sb_str(sb, "PROBE=OK sys=");
    sb_u64(sb, cur_sys);
    sb_str(sb, " bank=0x");
    sb_hex(sb, info.bank_va, 8);
    sb_str(sb, " direct=");
    sb_u64(sb, (uint64_t)info.use_direct_pcidma);
    sb_str(sb, " dmm_sz=");
    sb_u64(sb, dmm_sz);
    sb_str(sb, " drives=0x");
    sb_hex(sb, info.drives_mask, 8);
    sb_str(sb, " raw0=0x");
    sb_hex(sb, info.raw_slot0, 10);
    sb_str(sb, " raw1=0x");
    sb_hex(sb, info.raw_slot1, 10);
    sb_str(sb, " dma0=0x");
    sb_hex(sb, info.dma_slot0, 10);
    sb_str(sb, " dma1=0x");
    sb_hex(sb, info.dma_slot1, 10);
    sb_str(sb, " cap=");
    sb_u64(sb, info.cap_bytes);
    sb_str(sb, " geom=");
    sb_u64(sb, info.width);
    sb_ch(sb, 'x');
    sb_u64(sb, info.height);
    sb_str(sb, " active=");
    sb_u64(sb, info.active_w);
    sb_ch(sb, 'x');
    sb_u64(sb, info.active_h);
    sb_str(sb, " fbytes=");
    sb_u64(sb, info.frame_bytes);
    sb_str(sb, "\nTILE0=");
    for (int i = 0; i < 32; ++i) sb_hex(sb, info.sample32[i], 2);
    sb_ch(sb, '\n');
    write_status_file(sb.buf, (uint32_t)sb.len);
}

// Check media type (0 = CFexpress Type A / fast media, 1 = SD Card) via mpr::gp_paramBoard (+0x37b3a0)
static int get_drive_slot0(char drive) {
    if (g_host.mpr_base) {
        // Inline 512-byte mpr::g_msidconv @ libmpr.so + 0x37b1a0 (4 x 128-byte entries)
        const volatile char *ms = (const volatile char *)(g_host.mpr_base + 0x37b1a0ULL);
        for (int s = 0; s < 4; ++s) {
            if (ms[s * 128] == drive) return s;
        }
    }
    if (drive == 'A' || drive == 'O') return 0;
    if (drive == 'B' || drive == 'P') return 1;
    return -1;
}

static int is_drive_sd_card(char drive, int *out_slot_1based) {
    int slot0 = get_drive_slot0(drive);
    if (slot0 < 0) slot0 = 0;
    if (out_slot_1based) *out_slot_1based = slot0 + 1;
    if (g_host.mpr_base) {
        uint64_t pb = *(const volatile uint64_t *)(g_host.mpr_base + 0x37b3a0ULL);
        if (pb > 0x10000ULL && slot0 >= 0 && slot0 < 4) {
            uint32_t media_type = *(const volatile uint32_t *)(pb + 44ULL * (uint32_t)slot0 + 80ULL);
            return (media_type == 3U) ? 1 : 0;
        }
    }
    return 0;
}

static void log_rec_err(const char *stage, int rc, uint64_t extra = 0ULL, const char *path = 0) {
    char ebuf[256];
    StrBuf sb;
    sb_init(sb, ebuf, sizeof(ebuf));
    sb_str(sb, "REC_ERR stage=");
    sb_str(sb, stage);
    sb_str(sb, " rc=");
    if (rc < 0) { sb_ch(sb, '-'); sb_u64(sb, (uint64_t)(uint32_t)(-rc)); }
    else { sb_u64(sb, (uint64_t)(uint32_t)rc); }
    sb_str(sb, " extra=0x");
    sb_hex(sb, extra, 8);
    if (path && path[0]) {
        sb_str(sb, " path=");
        sb_str(sb, path);
    }
    sb_ch(sb, '\n');
    write_status_file(sb.buf, (uint32_t)sb.len);
}

static char choose_recording_drive(uint32_t rec_mode, int *out_is_sd, int *out_slot_1based) {
    (void)rec_mode;
    ensure_apis_resolved();
    if (!g_fsys.ok || !g_fsys.get_drives) return 0;
    uint32_t mask = g_fsys.get_drives();
    if (mask == 0U) return 0;

    // Prefer removable card slots (get_drive_slot0 >= 0), CFexpress Type A (sd == 0) first, SD card second!
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1U << i))) continue;
            char drv = (char)('A' + i);
            int slot0 = get_drive_slot0(drv);
            if (slot0 < 0) continue;
            int slot1 = slot0 + 1;
            int sd = is_drive_sd_card(drv, &slot1);
            if ((pass == 0 && sd == 0) || pass == 1) {
                *out_is_sd = sd;
                *out_slot_1based = slot1;
                return drv;
            }
        }
    }
    // Fallback when Fsys_GetMountDrives exposes a card letter (e.g. D: in Senser mode) not currently in g_msidconv
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1U << i))) continue;
        char drv = (char)('A' + i);
        uint64_t tfd = 0ULL;
        char p1[48], p2[48];
        StrBuf s1, s2;
        sb_init(s1, p1, sizeof(p1)); sb_ch(s1, drv); sb_str(s1, ":/PRIVATE/M4ROOT/MEDIAPRO.XML");
        sb_init(s2, p2, sizeof(p2)); sb_ch(s2, drv); sb_str(s2, ":/M4ROOT/MEDIAPRO.XML");
        if (g_fsys.open_fn(p1, &tfd, 1) == 0) {
            g_fsys.close_fn(tfd);
            *out_is_sd = 1;
            *out_slot_1based = 1;
            return drv;
        }
        if (g_fsys.open_fn(p2, &tfd, 1) == 0) {
            g_fsys.close_fn(tfd);
            *out_is_sd = 0;
            *out_slot_1based = 1;
            return drv;
        }
    }
    return 0;
}

static uint32_t parse_last_mp4_idx_in_buf(const char *buf, uint32_t len, uint32_t prev_last) {
    uint32_t last = prev_last;
    if (!buf || len < 9U) return last;
    for (uint32_t i = 0; i + 8U < len; ++i) {
        char c0 = buf[i];
        if (c0 != 'C' && c0 != 'c') continue;
        if (i > 0U && buf[i - 1U] != '/' && buf[i - 1U] != '"') continue;
        char d0 = buf[i + 1U], d1 = buf[i + 2U], d2 = buf[i + 3U], d3 = buf[i + 4U];
        if (d0 < '0' || d0 > '9' || d1 < '0' || d1 > '9' ||
            d2 < '0' || d2 > '9' || d3 < '0' || d3 > '9') continue;
        if (buf[i + 5U] != '.') continue;
        char e0 = buf[i + 6U], e1 = buf[i + 7U], e2 = buf[i + 8U];
        if ((e0 == 'M' || e0 == 'm') && (e1 == 'P' || e1 == 'p') && e2 == '4') {
            uint32_t v = (uint32_t)(d0 - '0') * 1000U +
                         (uint32_t)(d1 - '0') * 100U +
                         (uint32_t)(d2 - '0') * 10U +
                         (uint32_t)(d3 - '0');
            if (v >= 1U && v <= 9999U) last = v;
        }
    }
    return last;
}

static uint32_t find_last_mediapro_mp4_idx_on_drive(char drive, int is_sd) {
    ensure_apis_resolved();
    if (!g_fsys.ok || !g_fsys.open_fn || !g_fsys.read_fn || !g_fsys.close_fn) return 0U;

    static const char *const kXmlRel[2] = {
        ":/PRIVATE/M4ROOT/MEDIAPRO.XML",
        ":/M4ROOT/MEDIAPRO.XML"
    };
    int first = is_sd ? 0 : 1;
    for (int pass = 0; pass < 2; ++pass) {
        char xpath[64];
        StrBuf sb;
        sb_init(sb, xpath, sizeof(xpath));
        sb_ch(sb, drive);
        sb_str(sb, kXmlRel[(first + pass) & 1]);

        uint64_t xfd = 0ULL;
        if (g_fsys.open_fn(xpath, &xfd, 1) != 0) continue;

        uint32_t last = 0U;
        char xbuf[4112];
        uint64_t end_pos = 0ULL;
        if (g_fsys.seek_fn && g_fsys.seek_fn(xfd, 0LL, 2 /* SEEK_END */, &end_pos) == 0 && end_pos > 0ULL) {
            uint64_t tail_off = (end_pos > 4096ULL) ? (end_pos - 4096ULL) : 0ULL;
            uint64_t cur_pos = 0ULL;
            if (g_fsys.seek_fn(xfd, (int64_t)tail_off, 0 /* SEEK_SET */, &cur_pos) == 0) {
                int got = g_fsys.read_fn(xfd, xbuf, 4096U);
                if (got > 0) {
                    last = parse_last_mp4_idx_in_buf(xbuf, (uint32_t)got, 0U);
                }
            }
        }
        if (last == 0U) {
            uint64_t cur_pos = 0ULL;
            if (g_fsys.seek_fn) g_fsys.seek_fn(xfd, 0LL, 0 /* SEEK_SET */, &cur_pos);
            uint32_t carry = 0U;
            for (uint32_t iter = 0U; iter < 512U; ++iter) {
                int got = g_fsys.read_fn(xfd, xbuf + carry, 4096U);
                if (got <= 0) break;
                uint32_t tot = carry + (uint32_t)got;
                last = parse_last_mp4_idx_in_buf(xbuf, tot, last);
                if (tot >= 16U) {
                    sraw_copy(xbuf, xbuf + (tot - 16U), 16U);
                    carry = 16U;
                } else {
                    carry = tot;
                }
            }
        }
        g_fsys.close_fn(xfd);
        if (last > 0U) return last;
    }
    return 0U;
}

static uint32_t find_best_mediapro_mp4_idx(char preferred_drive, int preferred_is_sd) {
    uint32_t idx = find_last_mediapro_mp4_idx_on_drive(preferred_drive, preferred_is_sd);
    if (idx > 0U) return idx;
    if (!g_fsys.ok || !g_fsys.get_drives) return 0U;
    uint32_t mask = g_fsys.get_drives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1U << i))) continue;
        char drv = (char)('A' + i);
        if (drv == preferred_drive || get_drive_slot0(drv) < 0) continue;
        int sl = 1;
        int sd = is_drive_sd_card(drv, &sl);
        uint32_t cand = find_last_mediapro_mp4_idx_on_drive(drv, sd);
        if (cand > idx) idx = cand;
    }
    return idx;
}

static int prepare_clip_paths(char drive, int is_sd, int simultaneous_mp4,
                              char out_sraw[128], char out_wav[128],
                              char out_clip_name[48], char out_wav_name[48]) {
    ensure_apis_resolved();
    if (!g_fsys.ok) return -1;

    char dir[64];
    StrBuf dsb;
    sb_init(dsb, dir, sizeof(dir));
    sb_ch(dsb, drive);
    if (is_sd) {
        sb_str(dsb, ":/PRIVATE");
        if (!simultaneous_mp4) g_fsys.mkdir_fn(dir);
        sb_str(dsb, "/M4ROOT");
        if (!simultaneous_mp4) g_fsys.mkdir_fn(dir);
        sb_str(dsb, "/CLIP");
        if (!simultaneous_mp4) g_fsys.mkdir_fn(dir);
    } else {
        sb_str(dsb, ":/M4ROOT");
        if (!simultaneous_mp4) g_fsys.mkdir_fn(dir);
        sb_str(dsb, "/CLIP");
        if (!simultaneous_mp4) g_fsys.mkdir_fn(dir);
    }

    uint32_t start_idx = 1U;
    if (simultaneous_mp4) {
        uint32_t last_mp4 = find_best_mediapro_mp4_idx(drive, is_sd);
        if (last_mp4 >= 1U && last_mp4 < 9999U) {
            start_idx = last_mp4 + 1U;
        }
    }

    for (uint32_t step = 0U; step < 9999U; ++step) {
        uint32_t idx = ((start_idx - 1U + step) % 9999U) + 1U;
        StrBuf csb;
        sb_init(csb, out_sraw, 128);
        sb_str(csb, dir);
        sb_str(csb, "/C");
        sb_u32_pad(csb, idx, 4);
        sb_str(csb, ".SRAW");

        uint64_t tfd = 0;
        if (g_fsys.open_fn(out_sraw, &tfd, 1 /* read/exist check */) == 0) {
            g_fsys.close_fn(tfd);
            continue;
        }
        // Free clip number found!
        StrBuf wsb, n1, n2;
        sb_init(wsb, out_wav, 128);
        sb_str(wsb, dir);
        sb_str(wsb, "/C");
        sb_u32_pad(wsb, idx, 4);
        sb_str(wsb, ".WAV");

        sb_init(n1, out_clip_name, 48);
        sb_ch(n1, 'C');
        sb_u32_pad(n1, idx, 4);
        sb_str(n1, ".SRAW");

        sb_init(n2, out_wav_name, 48);
        sb_ch(n2, 'C');
        sb_u32_pad(n2, idx, 4);
        sb_str(n2, ".WAV");
        return 0;
    }
    return -2;
}

static void snap_standard_fps(uint64_t avg_period_ns, uint32_t *out_num, uint32_t *out_den) {
    struct Rate { uint32_t num; uint32_t den; uint64_t period_ns; };
    static const Rate kRates[] = {
        { 24000U, 1001U, 41708333ULL }, // 23.976p
        {    24U,    1U, 41666667ULL }, // 24.00p
        {    25U,    1U, 40000000ULL }, // 25.00p
        { 30000U, 1001U, 33366667ULL }, // 29.97p
        {    50U,    1U, 20000000ULL }, // 50.00p
        { 60000U, 1001U, 16683333ULL }, // 59.94p
        {   100U,    1U, 10000000ULL }, // 100.0p
        {120000U, 1001U,  8341667ULL }, // 119.88p
    };
    if (avg_period_ns < 4000000ULL || avg_period_ns > 100000000ULL) {
        *out_num = 25U;
        *out_den = 1U;
        return;
    }
    uint64_t best_diff = 0xffffffffffffffffULL;
    uint32_t best_num = 25U, best_den = 1U;
    for (uint32_t i = 0; i < sizeof(kRates) / sizeof(kRates[0]); ++i) {
        uint64_t d = (avg_period_ns > kRates[i].period_ns)
                         ? (avg_period_ns - kRates[i].period_ns)
                         : (kRates[i].period_ns - avg_period_ns);
        if (d < best_diff) {
            best_diff = d;
            best_num = kRates[i].num;
            best_den = kRates[i].den;
        }
    }
    *out_num = best_num;
    *out_den = best_den;
}

static inline int str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    uint32_t i = 0U;
    while (a[i] && b[i]) {
        if (ascii_upper(a[i]) != ascii_upper(b[i])) return 0;
        ++i;
    }
    return (a[i] == 0 && b[i] == 0) ? 1 : 0;
}

static inline int str_starts_ci(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    for (uint32_t i = 0U; prefix[i]; ++i) {
        if (!s[i] || ascii_upper(s[i]) != ascii_upper(prefix[i])) return 0;
    }
    return 1;
}

static void write_sraw_ext1_block(uint8_t *hdr, const LiveCamMeta *meta) {
    if (!hdr || !meta) return;
    uint8_t *ext = hdr + 512U;
    sraw_zero(ext, 256U);
    sraw_copy(ext + 0U, "SRAWEXT1", 8U);
    put_u32_le(ext + 8U,  1U);
    put_u32_le(ext + 12U, meta->f_number_x100);
    put_u32_le(ext + 16U, meta->focal_length_x100);
    put_u32_le(ext + 20U, meta->focal_length_35mm_x100);
    put_u32_le(ext + 24U, meta->focus_distance_mm);
    put_u32_le(ext + 28U, meta->base_iso ? meta->base_iso : meta->iso);
    put_u32_le(ext + 32U, meta->exposure_index ? meta->exposure_index : meta->iso);
    put_u16_le(ext + 36U, (uint16_t)meta->wb_tint_gm);
    put_u16_le(ext + 38U, (uint16_t)meta->wb_shift_ab);
    ext[40U] = meta->wb_mode;
    ext[41U] = meta->ae_mode;
    ext[42U] = meta->ibis_mode;
    ext[43U] = meta->picture_profile;
    put_u16_le(ext + 44U, meta->isp_wb_r_q12);
    put_u16_le(ext + 46U, meta->isp_wb_g_q12);
    put_u16_le(ext + 48U, meta->isp_wb_b_q12);
    put_u16_le(ext + 50U, (uint16_t)meta->exp_comp_x100);
    uint32_t l_len = sraw_strlen(meta->lens_model);
    if (l_len > 63U) l_len = 63U;
    if (l_len > 0U) sraw_copy(ext + 52U, meta->lens_model, l_len);
    uint32_t g_len = sraw_strlen(meta->gamma_equation);
    if (g_len > 31U) g_len = 31U;
    if (g_len > 0U) sraw_copy(ext + 116U, meta->gamma_equation, g_len);
    uint32_t c_len = sraw_strlen(meta->color_primaries);
    if (c_len > 31U) c_len = 31U;
    if (c_len > 0U) sraw_copy(ext + 148U, meta->color_primaries, c_len);
    uint32_t s_len = sraw_strlen(meta->camera_serial);
    if (s_len > 31U) s_len = 31U;
    if (s_len > 0U) sraw_copy(ext + 180U, meta->camera_serial, s_len);
}

static uint32_t compute_color_hint_flags(const LiveCamMeta *meta) {
    uint32_t color_flags = 1U | (1U << 1); // WB_PREMULTIPLIED + Sony Full-Frame D65 color matrix
    if (!meta) return color_flags;
    if (meta->is_slog3 || str_starts_ci(meta->gamma_equation, "S-LOG3")) {
        color_flags |= (1U << 2); // Bit 2: Shot in Sony S-Log3 / S-Gamut3.Cine
    }
    if (meta->explicit_wb) {
        color_flags |= (1U << 3); // Bit 3: Exact camera white balance Kelvin known (manual or hardware RTMD AWB)
    }
    if (str_eq_ci(meta->gamma_equation, "S-CINETONE")) {
        color_flags |= (1U << 4); // Bit 4: Shot in Sony S-Cinetone
    }
    if (str_starts_ci(meta->gamma_equation, "REC2100-HLG") || str_starts_ci(meta->gamma_equation, "HLG")) {
        color_flags |= (1U << 5); // Bit 5: Shot in Hybrid Log-Gamma (HLG)
    }
    if (str_starts_ci(meta->gamma_equation, "S-LOG2")) {
        color_flags |= (1U << 6); // Bit 6: Shot in Sony S-Log2
    }
    return color_flags;
}

// Freestanding SMPTE RDD 18 (Sony RTMD) lens converters (zero libm calls)
static uint32_t rdd18_fnumber_x100(uint16_t raw_be) {
    if (raw_be == 0U || raw_be == 0xFFFFU) return 0U;
    float x = 8.0f * (1.0f - (float)raw_be * (1.0f / 65536.0f));
    if (x < 0.0f) x = 0.0f;
    if (x > 8.0f) x = 8.0f;
    int xi = (int)x;
    float xf = x - (float)xi;
    // Minimax 2^xf on [0, 1] (< 1e-5 error)
    float p2 = 1.0f + xf * (0.693153f + xf * (0.240153f + xf * (0.055828f + xf * 0.008989f + xf * xf * 0.001877f)));
    float fn = p2 * (float)(1U << (uint32_t)xi);
    return (uint32_t)(fn * 100.0f + 0.5f);
}

static uint32_t rdd18_dist_mm_x100(uint16_t raw_be) {
    uint32_t mant = (uint32_t)(raw_be & 0x0FFFU);
    if (mant == 0U || raw_be == 0xFFFFU) return 0U;
    int exp10 = (int)((raw_be >> 12) & 0x0FU) - 11; // value_mm = mant * 10^(e - 13) -> mm * 100 = mant * 10^(e - 11)
    uint64_t val = (uint64_t)mant;
    if (exp10 > 0) {
        if (exp10 > 7) return 0U;
        for (int i = 0; i < exp10; ++i) val *= 10ULL;
    } else if (exp10 < 0) {
        int neg = -exp10;
        if (neg > 5) return 0U;
        uint64_t div = 1ULL;
        for (int i = 0; i < neg; ++i) div *= 10ULL;
        val = (val + (div >> 1)) / div;
    }
    return (val > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)val;
}

static int xml_extract_attr_after(const char *xml, uint32_t xml_len,
                                  const char *anchor_upper, const char *attr_upper,
                                  char *out_buf, uint32_t out_cap) {
    if (!xml || !anchor_upper || !attr_upper || !out_buf || out_cap == 0U) return 0;
    out_buf[0] = 0;
    uint32_t alen = sraw_strlen(anchor_upper);
    uint32_t klen = sraw_strlen(attr_upper);
    for (uint32_t i = 0U; i + alen + klen + 3U < xml_len; ++i) {
        uint32_t j = 0U;
        while (j < alen && ascii_upper(xml[i + j]) == anchor_upper[j]) ++j;
        if (j != alen) continue;
        // Scan up to end of tag '>' for attr_upper="
        for (uint32_t p = i + alen; p + klen + 2U < xml_len && xml[p] != '>'; ++p) {
            uint32_t m = 0U;
            while (m < klen && ascii_upper(xml[p + m]) == attr_upper[m]) ++m;
            if (m == klen && xml[p + klen] == '=' && xml[p + klen + 1U] == '"') {
                uint32_t v0 = p + klen + 2U;
                uint32_t w = 0U;
                while (v0 + w < xml_len && xml[v0 + w] != '"' && xml[v0 + w] != '\r' && xml[v0 + w] != '\n') {
                    if (w + 1U < out_cap) out_buf[w] = xml[v0 + w];
                    ++w;
                }
                out_buf[(w < out_cap) ? w : (out_cap - 1U)] = 0;
                return (out_buf[0] != 0) ? 1 : 0;
            }
        }
    }
    return 0;
}

static int parse_hex_byte(char hi, char lo, uint8_t *out) {
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    int h = nib(hi), l = nib(lo);
    if (h < 0 || l < 0) return 0;
    *out = (uint8_t)((h << 4) | l);
    return 1;
}

// Stamp exact hardware Sony RTMD (SMPTE RDD 18) + NonRealTimeMeta M01.XML recording parameters
// directly into Cxxxx.SRAW's 4096-byte header immediately after libmpr.so finalizes Cxxxx.MP4.
static void stamp_sraw_from_companion_media(const char *sraw_path) {
    if (!g_host_ready || !sraw_path || !sraw_path[0]) return;
    ensure_apis_resolved();
    if (!g_fsys.ok || !g_fsys.open_fn || !g_fsys.read_fn || !g_fsys.write_fn ||
        !g_fsys.seek_fn || !g_fsys.close_fn) return;

    uint32_t slen = sraw_strlen(sraw_path);
    if (slen < 7U || slen >= 120U) return;
    uint32_t dot = slen;
    for (uint32_t i = slen; i > 0U; --i) {
        if (sraw_path[i - 1U] == '.') { dot = i - 1U; break; }
    }
    if (dot == 0U || dot + 8U >= 128U) return;

    char mp4_path[128], xml_path[128];
    sraw_zero(mp4_path, sizeof(mp4_path));
    sraw_zero(xml_path, sizeof(xml_path));
    sraw_copy(mp4_path, sraw_path, dot);
    sraw_copy(mp4_path + dot, ".MP4", 5U);
    sraw_copy(xml_path, sraw_path, dot);
    sraw_copy(xml_path + dot, "M01.XML", 8U);

    // Allocate 24 KiB scratch buffer via anonymous mmap so libmpr.so stack usage stays < 512 B
    const uint64_t kScratchBytes = 24576ULL;
    long mr = g_host.sc6(222 /* mmap */, 0, (long)kScratchBytes, 3, 0x22, -1, 0);
    if (mr <= 0 || (uint64_t)mr >= 0xfffffffffffff000ULL) return;

    uint8_t *hdr_buf  = (uint8_t *)mr;          // 4096 B
    char    *xml_buf  = (char *)(mr + 4096ULL); // 4096 B
    uint8_t *rtmd_buf = (uint8_t *)(mr + 8192ULL); // 16384 B
    sraw_zero(hdr_buf, kScratchBytes);

    uint64_t rfd = 0ULL;
    if (g_fsys.open_fn(sraw_path, &rfd, 1 /* RDONLY */) != 0) {
        g_host.sc4(215, mr, (long)kScratchBytes, 0, 0);
        return;
    }
    int hgot = g_fsys.read_fn(rfd, hdr_buf, 4096U);
    g_fsys.close_fn(rfd);
    if (hgot != 4096 || hdr_buf[0] != 'A' || hdr_buf[1] != '7' || hdr_buf[4] != 'S' || get_u32_le(hdr_buf + 8U) != 3U) {
        g_host.sc4(215, mr, (long)kScratchBytes, 0, 0);
        return;
    }

    LiveCamMeta meta;
    sraw_zero(&meta, sizeof(meta));
    meta.iso              = get_u32_le(hdr_buf + 340U);
    meta.shutter_num      = get_u32_le(hdr_buf + 344U);
    meta.shutter_den      = get_u32_le(hdr_buf + 348U);
    meta.log_mode         = get_u32_le(hdr_buf + 352U);
    meta.shutter_ang_mdeg = get_u32_le(hdr_buf + 356U);
    meta.wb_kelvin        = get_u32_le(hdr_buf + 124U);
    uint32_t old_chint    = get_u32_le(hdr_buf + 88U);
    meta.is_slog3         = ((old_chint & 4U) != 0U) ? 1 : 0;
    meta.explicit_wb      = ((old_chint & 8U) != 0U) ? 1 : 0;
    meta.ibis_mode        = 0xFFU;
    meta.picture_profile  = 0xFFU;
    if (hdr_buf[512] == 'S' && hdr_buf[513] == 'R' && hdr_buf[514] == 'A' && hdr_buf[515] == 'W' &&
        hdr_buf[516] == 'E' && hdr_buf[517] == 'X' && hdr_buf[518] == 'T' && hdr_buf[519] == '1') {
        meta.base_iso       = get_u32_le(hdr_buf + 540U);
        meta.exposure_index = get_u32_le(hdr_buf + 544U);
        meta.wb_mode        = hdr_buf[552U];
        sraw_copy(meta.gamma_equation,  hdr_buf + 628U, 31U);
        sraw_copy(meta.color_primaries, hdr_buf + 660U, 31U);
    }

    int got_any = 0;
    uint32_t ltc_bcd = 0U;

    // 1. Parse companion CxxxxM01.XML (Lens modelName, CaptureGammaEquation, CaptureColorPrimaries, LtcChange)
    uint64_t xfd = 0ULL;
    if (g_fsys.open_fn(xml_path, &xfd, 1 /* RDONLY */) == 0) {
        int xgot = g_fsys.read_fn(xfd, xml_buf, 4095U);
        g_fsys.close_fn(xfd);
        if (xgot > 32) {
            xml_buf[xgot] = 0;
            uint32_t xlen = (uint32_t)xgot;
            if (xml_extract_attr_after(xml_buf, xlen, "<LENS", "MODELNAME", meta.lens_model, sizeof(meta.lens_model))) {
                got_any = 1;
            }
            if (xml_extract_attr_after(xml_buf, xlen, "CAPTUREGAMMAEQUATION\"", "VALUE", meta.gamma_equation, sizeof(meta.gamma_equation))) {
                meta.is_slog3 = str_starts_ci(meta.gamma_equation, "S-LOG3") ? 1 : 0;
                got_any = 1;
            }
            if (xml_extract_attr_after(xml_buf, xlen, "CAPTURECOLORPRIMARIES\"", "VALUE", meta.color_primaries, sizeof(meta.color_primaries))) {
                got_any = 1;
            }
            char ltc_hex[16];
            if (xml_extract_attr_after(xml_buf, xlen, "<LTCCHANGE FRAMECOUNT=\"0\"", "VALUE", ltc_hex, sizeof(ltc_hex)) &&
                sraw_strlen(ltc_hex) == 8U) {
                uint8_t ff = 0, ss = 0, mm = 0, hh = 0;
                if (parse_hex_byte(ltc_hex[0], ltc_hex[1], &ff) &&
                    parse_hex_byte(ltc_hex[2], ltc_hex[3], &ss) &&
                    parse_hex_byte(ltc_hex[4], ltc_hex[5], &mm) &&
                    parse_hex_byte(ltc_hex[6], ltc_hex[7], &hh)) {
                    ltc_bcd = ((uint32_t)hh << 24) | ((uint32_t)mm << 16) | ((uint32_t)ss << 8) | (uint32_t)ff;
                    got_any = 1;
                }
            }
        }
    }

    // 2. Parse companion Cxxxx.MP4 Sony RTMD Sample 0 (fixed offset 0x20000 = 131072 B inside mdat)
    uint64_t mfd = 0ULL;
    if (g_fsys.open_fn(mp4_path, &mfd, 1 /* RDONLY */) == 0) {
        uint64_t spos = 0ULL;
        int rgot = 0;
        if (g_fsys.seek_fn(mfd, 131072LL, 0 /* SEEK_SET */, &spos) == 0) {
            rgot = g_fsys.read_fn(mfd, rtmd_buf, 16384U);
        }
        g_fsys.close_fn(mfd);

        if (rgot >= 64) {
            uint32_t rlen = (uint32_t)rgot;
            uint32_t off  = get_u16_be(rtmd_buf);
            if (off + 20U > rlen || rtmd_buf[off] != 0x06U || rtmd_buf[off + 1U] != 0x0eU) {
                off = rlen;
                for (uint32_t s = 0U; s + 20U <= rlen && s < 512U; ++s) {
                    if (rtmd_buf[s] == 0x06U && rtmd_buf[s + 1U] == 0x0eU &&
                        rtmd_buf[s + 2U] == 0x2bU && rtmd_buf[s + 3U] == 0x34U &&
                        rtmd_buf[s + 4U] == 0x02U && rtmd_buf[s + 5U] == 0x53U) {
                        off = s;
                        break;
                    }
                }
            }
            uint16_t b_fallback_q12 = 0U;
            while (off + 20U <= rlen &&
                   rtmd_buf[off] == 0x06U && rtmd_buf[off + 1U] == 0x0eU &&
                   rtmd_buf[off + 2U] == 0x2bU && rtmd_buf[off + 3U] == 0x34U) {
                uint8_t lb = rtmd_buf[off + 16U];
                uint32_t klen = 0U, hlen = 17U;
                if ((lb & 0x80U) == 0U) {
                    klen = lb;
                } else {
                    uint32_t nb = lb & 0x7FU;
                    if (nb == 0U || nb > 4U || off + 17U + nb > rlen) break;
                    for (uint32_t b = 0U; b < nb; ++b) {
                        klen = (klen << 8) | (uint32_t)rtmd_buf[off + 17U + b];
                    }
                    hlen = 17U + nb;
                }
                if (off + hlen > rlen) break;
                uint32_t kend = (klen > rlen - (off + hlen)) ? rlen : (off + hlen + klen);

                if (rtmd_buf[off + 4U] == 0x02U && rtmd_buf[off + 5U] == 0x53U &&
                    rtmd_buf[off + 6U] == 0x01U && rtmd_buf[off + 7U] == 0x01U) {
                    uint32_t cur = off + hlen;
                    while (cur + 4U <= kend) {
                        uint16_t tag  = get_u16_be(rtmd_buf + cur);
                        uint16_t ilen = get_u16_be(rtmd_buf + cur + 2U);
                        if (cur + 4U + (uint32_t)ilen > kend) break;
                        const uint8_t *vp = rtmd_buf + cur + 4U;

                        if (tag == 0x8000U && ilen == 2U) {
                            uint32_t fn = rdd18_fnumber_x100(get_u16_be(vp));
                            if (fn > 0U) { meta.f_number_x100 = fn; got_any = 1; }
                        } else if (tag == 0x8001U && ilen == 2U) {
                            uint32_t fd_x100 = rdd18_dist_mm_x100(get_u16_be(vp));
                            if (fd_x100 > 0U) { meta.focus_distance_mm = (fd_x100 + 50U) / 100U; got_any = 1; }
                        } else if (tag == 0x8004U && ilen == 2U) {
                            uint32_t fl35 = rdd18_dist_mm_x100(get_u16_be(vp));
                            if (fl35 > 0U) { meta.focal_length_35mm_x100 = fl35; got_any = 1; }
                        } else if (tag == 0x8005U && ilen == 2U) {
                            uint32_t fl = rdd18_dist_mm_x100(get_u16_be(vp));
                            if (fl > 0U) { meta.focal_length_x100 = fl; got_any = 1; }
                        } else if (tag == 0x8100U && ilen == 16U) {
                            meta.ae_mode = vp[13];
                        } else if (tag == 0x8108U && ilen == 4U) {
                            uint32_t wbk = get_u32_be(vp);
                            if (wbk >= 1800U && wbk <= 15000U) {
                                meta.wb_kelvin   = wbk;
                                meta.explicit_wb = 1;
                                got_any          = 1;
                            }
                        } else if (tag == 0x8109U && ilen == 8U) {
                            uint32_t sn = get_u32_be(vp + 0U);
                            uint32_t sd = get_u32_be(vp + 4U);
                            if (sn > 0U && sd > 0U) {
                                meta.shutter_num = sn;
                                meta.shutter_den = sd;
                                got_any          = 1;
                            }
                        } else if (tag == 0x810dU && ilen == 1U) {
                            meta.wb_mode = vp[0];
                        } else if (tag == 0x8114U && ilen >= 12U) {
                            uint32_t sp = 0U;
                            while (sp < ilen && vp[sp] != 0U && vp[sp] != ' ') ++sp;
                            while (sp < ilen && vp[sp] == ' ') ++sp;
                            uint32_t w = 0U;
                            while (sp + w < ilen && vp[sp + w] >= 33U && vp[sp + w] < 127U && w + 1U < sizeof(meta.camera_serial)) {
                                meta.camera_serial[w] = (char)vp[sp + w];
                                ++w;
                            }
                            meta.camera_serial[w] = 0;
                        } else if (tag == 0x8115U && ilen == 2U) {
                            uint32_t v_iso = get_u16_be(vp);
                            if (v_iso >= 40U && v_iso <= 512000U) { meta.iso = v_iso; got_any = 1; }
                        } else if (tag == 0x8119U && ilen == 4U) {
                            uint32_t v_ei = get_u32_be(vp);
                            if (v_ei >= 40U && v_ei <= 512000U) { meta.exposure_index = v_ei; got_any = 1; }
                        } else if (tag == 0x811eU && ilen == 4U) {
                            uint32_t v_base = get_u32_be(vp);
                            if (v_base >= 40U && v_base <= 512000U) { meta.base_iso = v_base; got_any = 1; }
                        } else if (tag == 0xe503U && ilen == 1U) {
                            meta.ibis_mode = vp[0];
                        } else if (tag == 0xe54dU && ilen == 2U) {
                            meta.isp_wb_r_q12 = get_u16_be(vp);
                        } else if (tag == 0xe54eU && ilen == 2U) {
                            b_fallback_q12 = get_u16_be(vp);
                        } else if (tag == 0xe54fU && ilen == 2U) {
                            meta.isp_wb_g_q12 = get_u16_be(vp);
                        } else if (tag == 0xe550U && ilen == 2U) {
                            meta.isp_wb_b_q12 = get_u16_be(vp);
                        }
                        cur += 4U + (uint32_t)ilen;
                    }
                }
                if (kend <= off) break;
                off = kend;
            }
            if (meta.isp_wb_b_q12 == 0U && b_fallback_q12 != 0U) {
                meta.isp_wb_b_q12 = b_fallback_q12;
            }
        }
    }

    if (got_any) {
        if (meta.base_iso == 0U) meta.base_iso = infer_a7s3_dual_base_iso(meta.iso, meta.is_slog3, meta.log_mode);
        if (meta.exposure_index == 0U) meta.exposure_index = meta.iso;
        put_u32_le(hdr_buf + 88U, compute_color_hint_flags(&meta));
        if (ltc_bcd != 0U) {
            put_u32_le(hdr_buf + 100U, ltc_bcd);
        }
        if (meta.wb_kelvin >= 1800U && meta.wb_kelvin <= 15000U) {
            put_u32_le(hdr_buf + 124U, meta.wb_kelvin);
        }
        if (meta.iso > 0U) put_u32_le(hdr_buf + 340U, meta.iso);
        if (meta.shutter_num > 0U && meta.shutter_den > 0U) {
            put_u32_le(hdr_buf + 344U, meta.shutter_num);
            put_u32_le(hdr_buf + 348U, meta.shutter_den);
        }
        write_sraw_ext1_block(hdr_buf, &meta);

        uint64_t wfd = 0ULL;
        // Fsys_Open flags = 3 (READ | WRITE without CREAT/TRUNC) updates header in-place
        if (g_fsys.open_fn(sraw_path, &wfd, 3) == 0) {
            uint64_t sp = 0ULL;
            if (g_fsys.seek_fn(wfd, 0LL, 0 /* SEEK_SET */, &sp) == 0) {
                g_fsys.write_fn(wfd, hdr_buf, 4096U);
            }
            if (g_fsys.flush_fn) g_fsys.flush_fn(wfd);
            g_fsys.close_fn(wfd);
            log_mpr_event("STAMP_EXT", meta.wb_kelvin, ((uint64_t)meta.f_number_x100 << 16) | meta.shutter_den, sraw_path);
        }
    }

    g_host.sc4(215 /* munmap */, mr, (long)kScratchBytes, 0, 0);
}

// Build 4096-byte SRAW v3 file header (100% compatible with Premiere Pro SRAWImporter.bundle & SRAW v3 tools)
static void build_sraw_v3_header(uint8_t hdr[kSrawHdrBytes],
                                 uint32_t mode_key,
                                 uint32_t raw_fmt,
                                 uint32_t width, uint32_t height,
                                 uint32_t active_w, uint32_t active_h,
                                 uint32_t frame_bytes,
                                 uint64_t total_frames,
                                 uint32_t fps_num, uint32_t fps_den,
                                 uint32_t vfc_period_us,
                                 uint32_t start_tc_bcd,
                                 uint64_t bext_time_ref,
                                 int has_audio,
                                 int card_slot, int is_sd,
                                 const char *clip_name,
                                 const char *wav_name,
                                 const char *datetime_str,
                                 uint64_t index_offset,
                                 uint64_t clip_uid,
                                 uint32_t ring_drops,
                                 uint64_t aud_index_offset = 0ULL,
                                 uint64_t aud_total_pcm_bytes = 0ULL,
                                 uint32_t aud_trim_lead_bytes = 0U,
                                 const LiveCamMeta *meta = 0) {
    sraw_zero(hdr, kSrawHdrBytes);
    sraw_copy(hdr + 0, "A7S3SRAW", 8);
    put_u32_le(hdr + 8,  3U); // SRAW v3
    put_u32_le(hdr + 12, mode_key);
    put_u32_le(hdr + 16, width);
    put_u32_le(hdr + 20, height);
    put_u32_le(hdr + 24, active_w ? active_w : width);
    put_u32_le(hdr + 28, active_h ? active_h : height);
    put_u64_le(hdr + 32, (uint64_t)frame_bytes);
    put_u64_le(hdr + 40, total_frames);
    put_u32_le(hdr + 48, raw_fmt); // 4 = RDC4, 5 = RDC5, 6 = RDC6 SRAW-HQ, 7 = RDC7 SRAW-LT v3
    put_u32_le(hdr + 52, fps_num);
    put_u32_le(hdr + 56, fps_den);
    put_u32_le(hdr + 60, vfc_period_us);

    put_u32_le(hdr + 64, kSrawHdrBytes);
    put_u32_le(hdr + 68, kSrawFrameHdrBytes);
    put_u32_le(hdr + 72, 0U);     // cfa_pattern = 0 (RGGB)
    put_u32_le(hdr + 76, 512U);   // black_level = 512 (14-bit domain -> 2048 in 16-bit)
    put_u32_le(hdr + 80, 65535U); // white_level = 65535
    put_u32_le(hdr + 84, 12U);    // bit_depth = 12
    put_u32_le(hdr + 88, compute_color_hint_flags(meta));
    put_u32_le(hdr + 100, start_tc_bcd);
    put_u64_le(hdr + 104, bext_time_ref);
    put_u32_le(hdr + 112, has_audio ? 48000U : 0U);
    hdr[116] = has_audio ? 2U : 0U;
    hdr[118] = has_audio ? 16U : 0U;
    uint32_t media_code = is_sd ? 1U : 2U;
    put_u32_le(hdr + 120, ((uint32_t)card_slot & 0xffU) | (media_code << 8));
    put_u32_le(hdr + 124, (meta && meta->wb_kelvin >= 2000U) ? meta->wb_kelvin : 5500U);
    sraw_copy(hdr + 128, "SONY", 5);
    sraw_copy(hdr + 144, "ILCE-7SM3", 10);
    if (clip_name) sraw_copy(hdr + 176, clip_name, sraw_strlen(clip_name) < 31U ? sraw_strlen(clip_name) : 31U);
    if (wav_name && has_audio) sraw_copy(hdr + 208, wav_name, sraw_strlen(wav_name) < 31U ? sraw_strlen(wav_name) : 31U);
    if (datetime_str) sraw_copy(hdr + 240, datetime_str, sraw_strlen(datetime_str) < 23U ? sraw_strlen(datetime_str) : 23U);
    put_u64_le(hdr + 264, index_offset);
    put_u64_le(hdr + 272, aud_index_offset);
    put_u64_le(hdr + 280, aud_total_pcm_bytes);
    put_u32_le(hdr + 288, aud_trim_lead_bytes);

    uint32_t def_sh_den = (fps_num / (fps_den ? fps_den : 1U)) * 2U;
    if (def_sh_den == 0U) def_sh_den = 50U;
    put_u32_le(hdr + 340, (meta && meta->iso > 0U) ? meta->iso : 800U);
    put_u32_le(hdr + 344, (meta && meta->shutter_num > 0U) ? meta->shutter_num : 1U);
    put_u32_le(hdr + 348, (meta && meta->shutter_den > 0U) ? meta->shutter_den : def_sh_den);
    put_u32_le(hdr + 352, meta ? meta->log_mode : 0U);
    put_u32_le(hdr + 356, meta ? meta->shutter_ang_mdeg : 0U);
    put_u64_le(hdr + 364, clip_uid);
    put_u32_le(hdr + 412, ring_drops);
    if (meta && meta->has_ext_meta) {
        write_sraw_ext1_block(hdr, meta);
    }
}

static void build_bwf_wav_header_4096(uint8_t hdr[4096], uint32_t pcm_bytes,
                                      uint64_t bext_time_ref, const char *datetime_str) {
    sraw_zero(hdr, 4096U);
    uint32_t max_pcm = 0xfffff000U;
    if (pcm_bytes > max_pcm) pcm_bytes = max_pcm;
    sraw_copy(hdr + 0, "RIFF", 4);
    put_u32_le(hdr + 4, pcm_bytes + (4096U - 8U));
    sraw_copy(hdr + 8, "WAVE", 4);
    sraw_copy(hdr + 12, "fmt ", 4);
    put_u32_le(hdr + 16, 16U);
    put_u16_le(hdr + 20, 1U);       // PCM
    put_u16_le(hdr + 22, 2U);       // Stereo
    put_u32_le(hdr + 24, 48000U);   // 48 kHz
    put_u32_le(hdr + 28, 192000U);  // 48000 * 4
    put_u16_le(hdr + 32, 4U);       // block_align = 4
    put_u16_le(hdr + 34, 16U);      // 16-bit

    // EBU Tech 3285 bext chunk (offset 36..645, payload 602 B)
    sraw_copy(hdr + 36, "bext", 4);
    put_u32_le(hdr + 40, 602U);
    uint8_t *bext = hdr + 44;
    sraw_copy(bext + 0, "SONY ILCE-7SM3 12-BIT SRAW AUDIO", 32);
    sraw_copy(bext + 256, "SONY ILCE-7SM3", 14);
    if (datetime_str && sraw_strlen(datetime_str) >= 19U) {
        sraw_copy(bext + 320, datetime_str, 10);     // YYYY-MM-DD
        sraw_copy(bext + 330, datetime_str + 11, 8); // HH:MM:SS
    }
    put_u64_le(bext + 338, bext_time_ref);
    put_u16_le(bext + 346, 1U); // BWF v1

    // JUNK sector-alignment padding (offset 646..4087, payload 3434 B) + data header (4088..4095)
    sraw_copy(hdr + 646, "JUNK", 4);
    put_u32_le(hdr + 650, 3434U);
    sraw_copy(hdr + 4088, "data", 4);
    put_u32_le(hdr + 4092, pcm_bytes);
}

struct RecSession;
struct LtWorkerArg {
    RecSession *ctx;
    uint32_t    worker_idx; // 0..2 -> strips 1..3
};

// Active recording session context (mmap-allocated -> offset 0 and +4096 are 4 KiB page-aligned!)
struct RecSession {
    uint8_t  hdr4k[4096];
    uint8_t  whdr4k[4096];
    char     drive;
    int      is_sd;
    int      slot_1based;
    char     sraw_path[128];
    char     wav_path[128];
    char     clip_name[48];
    char     wav_name[48];
    char     datetime_str[24];
    uint32_t start_tc_bcd;
    uint64_t bext_time_ref;
    uint64_t clip_uid;

    // Ring buffer (power-of-two or modulo multiple of 4 MiB)
    uint8_t          *ring_mem;
    uint64_t          ring_bytes;
    volatile uint64_t ring_prefaulted;
    volatile uint64_t write_pos;
    volatile uint64_t disk_pos;
    volatile int      capture_done;
    volatile int      writer_err;

    // File handle
    uint64_t sraw_fd;
    int      mrec_entered;
    int      pg_entered;
    int      simultaneous_mp4;

    // Geometry, codec & timing
    uint32_t mode_key;
    uint32_t raw_fmt;          // 4U = RDC4 (60 B/tile), 5U = RDC5 (64 B/tile), 6U = RDC6 SRAW-HQ (128 B/tile), 7U = RDC7 SRAW-LT v3 (VBR ~28 B/tile)
    uint32_t width;
    uint32_t height;
    uint32_t active_w;
    uint32_t active_h;
    uint32_t rdc6_frame_bytes; // hardware CP DMA size (e.g. 12,212,224 B for 4288x2848)
    uint32_t frame_bytes;      // nominal / average SRAW payload size
    uint32_t max_frame_bytes;  // worst-case per-frame ring reservation
    uint64_t total_payload_bytes_sum;
    uint32_t fps_num;
    uint32_t fps_den;
    int      have_hw_fps;
    int      is_sq_mode;
    volatile uint64_t first_video_ns;
    volatile uint64_t last_video_ns;

    uint64_t dma_total_ns;

    // Multi-Core ARM64 NEON Direct Compressed-Domain SRAW LT (RDC7 / RDC5 / RDC4) transcoder
    const uint8_t    *lt_src_rdc6;
    uint64_t          lt_ring_payload_pos;
    uint8_t          *lt_row_buf;
    uint64_t          lt_row_buf_bytes;
    uint32_t          lt_row_stride;
    uint32_t          lt_row_lens[1536];
    alignas(16) uint8_t rdc7_hdr_buf[6176];
    uint32_t          lt_cols_tile;
    uint32_t          lt_rows_half;
    uint32_t          lt_strips_total;
    uint32_t          lt_workers_count;
    volatile uint64_t lt_work_cursor; // (uint64_t(seq) << 32) | next_row
    volatile uint32_t lt_rows_done;
    volatile uint32_t lt_job_seq;
    volatile int      lt_workers_stop;
    volatile int      lt_worker_exited[3];
    LtWorkerArg       lt_args[3];
    uint64_t          lt_enc_total_ns;
    uint32_t          lt_s0_aff;
    volatile uint32_t lt_w2_aff;
    uint64_t          lt_s0_rows_total;

    // O(1) A7M4INDX video frame index + A7S3AUDX unlimited embedded audio index
    uint8_t *idx_entries;     // kSrawMaxIndexFrames * 16 B = 1 MiB
    uint32_t idx_count;
    uint8_t *aud_idx_entries; // kSrawMaxIndexFrames * 16 B = 1 MiB (~45+ min continuous audio!)
    uint32_t aud_idx_count;

    // Audio (16 MiB lock-free circular SPSC ring = ~87s cushion + unlimited AUD3 streaming to .SRAW)
    uint8_t          *aud_buf;
    uint32_t          aud_cap;
    volatile uint64_t aud_write_pos;
    volatile uint64_t aud_stream_pos;
    volatile uint64_t first_audio_ns;
    volatile int      audio_stop;
    volatile int      audio_ok;
    volatile int      audio_finished;
};

// Pre-fault MAP_ANON pages during ARMING so zero minor page-fault stalls occur during VSYNC capture
static void prefault_anon_pages(uint8_t *mem, uint64_t bytes) {
    if (!mem || bytes == 0ULL) return;
    volatile uint8_t *p = (volatile uint8_t *)mem;
    for (uint64_t off = 0ULL; off < bytes; off += 4096ULL) {
        p[off] = 0U;
    }
    p[bytes - 1ULL] = 0U;
}

static inline void ring_write_at(RecSession *ctx, uint64_t pos, const void *src, uint64_t len) {
    const uint8_t *s = (const uint8_t *)src;
    while (len > 0ULL) {
        uint64_t off = pos % ctx->ring_bytes;
        uint64_t chunk = ctx->ring_bytes - off;
        if (chunk > len) chunk = len;
        sraw_copy(ctx->ring_mem + off, s, chunk);
        s += chunk;
        pos += chunk;
        len -= chunk;
    }
}

// ---------- Ultra-Fast 4-Core ARM64 NEON Direct Compressed-Domain RDC6 (128B) -> RDC4 SRAW-LT (60B) ----------
// Requantizes hardware BIONZ XR RDC6 companded deltas in ~62 loop instructions/tile (60 B / 64x2 tile:
// 100% 4-bit Green [70.6 dB] + 2-bit single-TBL Red/Blue [62.9 dB S-Log3 PSNR], zero stack spills, zero LUTs)!

// ---------- RDC5 (SRAW LT v2, raw_fmt = 5, 64 B / 64x2 tile) 4-Core ARM64 NEON Sub-Block + Log Chroma-Diff Encoder ----------
static const int32_t kRdc5GStep7Tbl[16] = {
    0, 1, 2, 4, 7, 12, 20, 32, 50, 76, 112, 162, 230, 320, 440, 586
};
static const int32_t kRdc7CStep1Tbl[16] = {
    0, 2, 4, 7, 12, 20, 32, 48, 70, 100, 140, 200, 280, 400, 560, 800
};
static const int32_t kRdc5CStep3Tbl[16] = {
    0, 1, 2, 4, 7, 12, 20, 33, 54, 88, 140, 220, 340, 520, 800, 1366
};

struct Rdc5FastLuts {
    alignas(16) uint8_t imin_gather[32][32];
    uint8_t  g_step_idx[4096];
    uint8_t  c1_step_idx[4096];
    uint8_t  c_step_idx[4096];
    int16_t  g_recip13[16];
    int16_t  c_recip13[16];
    uint16_t g_half[16];
    uint16_t c_half[16];
    uint8_t  max_vb_sat[16];
    uint8_t  max_va_sat[16];
    int      ready;
};

static Rdc5FastLuts g_f5;

static void init_rdc5_fast_luts(void) {
    if (g_f5.ready) return;
    static const int32_t kScale14X2[16] = {
        2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384
    };
    for (int im = 0; im < 32; ++im) {
        for (int k = 0; k < 32; ++k) {
            g_f5.imin_gather[im][k] = (uint8_t)((k < im) ? k : ((k == im) ? 31 : (k - 1)));
        }
    }
    for (int s = 0; s < 16; ++s) {
        int mv = (32768 + kScale14X2[s] - 1) / kScale14X2[s];
        g_f5.max_vb_sat[s] = (uint8_t)(mv > 255 ? 255 : mv);
        g_f5.max_va_sat[s] = (uint8_t)(mv > 127 ? 127 : mv);
    }
    for (int span = 0; span < 4096; ++span) {
        uint8_t gs = 15U, c1 = 15U, cs = 15U;
        for (uint8_t i = 0U; i < 16U; ++i) {
            if (7 * kRdc5GStep7Tbl[i] >= span) { gs = i; break; }
        }
        for (uint8_t i = 0U; i < 16U; ++i) {
            if (kRdc7CStep1Tbl[i] + (kRdc7CStep1Tbl[i] >> 1) >= span) { c1 = i; break; }
        }
        for (uint8_t i = 0U; i < 16U; ++i) {
            if (3 * kRdc5CStep3Tbl[i] >= span) { cs = i; break; }
        }
        g_f5.g_step_idx[span]  = gs;
        g_f5.c1_step_idx[span] = c1;
        g_f5.c_step_idx[span]  = cs;
    }
    for (int i = 0; i < 16; ++i) {
        int gs = kRdc5GStep7Tbl[i];
        int cs = kRdc5CStep3Tbl[i];
        g_f5.g_half[i]    = (uint16_t)(gs >> 1);
        g_f5.c_half[i]    = (uint16_t)(cs >> 1);
        g_f5.g_recip13[i] = (gs <= 0) ? 0 : (int16_t)((8192 + gs - 1) / gs);
        g_f5.c_recip13[i] = (cs <= 0) ? 0 : (int16_t)((8192 + cs - 1) / cs);
    }
    g_f5.ready = 1;
}

#if defined(__aarch64__)
typedef uint16_t sraw_u16_ua __attribute__((aligned(1)));
typedef uint32_t sraw_u32_ua __attribute__((aligned(1)));
typedef uint64_t sraw_u64_ua __attribute__((aligned(1)));

static inline uint32_t swar_pack8x3(uint64_t b8) {
    uint64_t p16 = (b8 | (b8 >> 5)) & 0x003F003F003F003FULL;
    uint64_t p32 = (p16 | (p16 >> 10)) & 0x00000FFF00000FFFULL;
    return (uint32_t)(p32 | (p32 >> 20));
}

static inline uint16_t swar_pack8x2(uint64_t c8) {
    uint64_t c16 = (c8 | (c8 >> 6)) & 0x000F000F000F000FULL;
    uint64_t c32 = (c16 | (c16 >> 12)) & 0x000000FF000000FFULL;
    return (uint16_t)(c32 | (c32 >> 24));
}

__attribute__((always_inline))
static inline void encode_rdc5_half_fast_neon(
    uint64_t w0,
    uint8x16_t xa0, uint8x16_t xb0, uint8x16_t xa1, uint8x16_t xb1,
    uint8x16_t v_vb_hi, uint8x16_t v_b0_mask,
    uint8x16_t v_va_hi0, uint8x16_t v_va_lo0,
    uint8x16_t v_va_hi1, uint8x16_t v_va_lo1,
    int8x16_t v_lsh, int8x16_t v_rsh,
    int swap_ab,
    uint8_t *out32)
{
    static const uint16_t kScale14X2[16] = {
        2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384
    };
    uint32_t b_step   = (uint32_t)((w0 >> 59) & 0xFU);
    uint16_t b_min_x2 = (uint16_t)(((w0 >> 45) & 0x3FFFU) << 1);
    uint32_t b_imin   = (uint32_t)((w0 >> 40) & 31U);
    uint16_t b_scale  = kScale14X2[b_step];

    uint32_t a_step   = (uint32_t)((w0 >> 28) & 0xFU);
    uint16_t a_min_x2 = (uint16_t)(((w0 >> 14) & 0x3FFFU) << 1);
    uint32_t a_imin   = (uint32_t)((w0 >> 9) & 31U);
    uint16_t a_scale  = kScale14X2[a_step];

    const uint16x8_t v_32768 = vdupq_n_u16(32768U);
    const uint16x8_t v_4095  = vdupq_n_u16(4095U);
    const uint16x8_t v_7     = vdupq_n_u16(7U);
    const uint16x8_t v_3     = vdupq_n_u16(3U);

    uint8x16x2_t ba1    = { { xb1, xa1 } };
    uint8x16x2_t vb_tbl = { { vextq_u8(xb0, xb1, 3), vqtbl2q_u8(ba1, v_vb_hi) } };
    uint8x16_t vmax_vb  = vdupq_n_u8(g_f5.max_vb_sat[b_step]);
    uint8x16_t gd0 = vminq_u8(vqtbl2q_u8(vb_tbl, vld1q_u8(g_f5.imin_gather[b_imin] + 0)),  vmax_vb);
    uint8x16_t gd1 = vminq_u8(vqtbl2q_u8(vb_tbl, vld1q_u8(g_f5.imin_gather[b_imin] + 16)), vmax_vb);

    uint16x8_t v_bmin = vdupq_n_u16(b_min_x2);
    uint16x8_t g0 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin, vmulq_n_u16(vmovl_u8(vget_low_u8(gd0)),  b_scale)), v_32768), 3), v_4095);
    uint16x8_t g1 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin, vmulq_n_u16(vmovl_u8(vget_high_u8(gd0)), b_scale)), v_32768), 3), v_4095);
    uint16x8_t g2 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin, vmulq_n_u16(vmovl_u8(vget_low_u8(gd1)),  b_scale)), v_32768), 3), v_4095);
    uint16x8_t g3 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin, vmulq_n_u16(vmovl_u8(vget_high_u8(gd1)), b_scale)), v_32768), 3), v_4095);

    uint16_t gm0 = vminvq_u16(g0), gx0 = vmaxvq_u16(g0);
    uint16_t gm1 = vminvq_u16(g1), gx1 = vmaxvq_u16(g1);
    uint16_t gm2 = vminvq_u16(g2), gx2 = vmaxvq_u16(g2);
    uint16_t gm3 = vminvq_u16(g3), gx3 = vmaxvq_u16(g3);

    uint32_t si0 = g_f5.g_step_idx[gx0 - gm0];
    uint32_t si1 = g_f5.g_step_idx[gx1 - gm1];
    uint32_t si2 = g_f5.g_step_idx[gx2 - gm2];
    uint32_t si3 = g_f5.g_step_idx[gx3 - gm3];

    uint64_t ghdr64 = ((uint64_t)((gm0 & 0xFFFU) | (si0 << 12))) |
                      ((uint64_t)((gm1 & 0xFFFU) | (si1 << 12)) << 16) |
                      ((uint64_t)((gm2 & 0xFFFU) | (si2 << 12)) << 32) |
                      ((uint64_t)((gm3 & 0xFFFU) | (si3 << 12)) << 48);
    *(sraw_u64_ua *)(out32 + 0) = ghdr64;

    auto quant_g = [&](uint16x8_t gv, uint16_t gm, uint32_t si, uint16x8_t &out_rec) -> uint8x8_t {
        uint16_t st = (uint16_t)kRdc5GStep7Tbl[si];
        int16x8_t x4 = vreinterpretq_s16_u16(vshlq_n_u16(vaddq_u16(vsubq_u16(gv, vdupq_n_u16(gm)), vdupq_n_u16(g_f5.g_half[si])), 2));
        uint16x8_t qv = vminq_u16(vreinterpretq_u16_s16(vqdmulhq_n_s16(x4, g_f5.g_recip13[si])), v_7);
        out_rec = vminq_u16(vaddq_u16(vdupq_n_u16(gm), vmulq_n_u16(qv, st)), v_4095);
        return vmovn_u16(qv);
    };

    uint16x8_t gr0, gr1, gr2, gr3;
    uint8x8_t qg0 = quant_g(g0, gm0, si0, gr0);
    uint8x8_t qg1 = quant_g(g1, gm1, si1, gr1);
    uint8x8_t qg2 = quant_g(g2, gm2, si2, gr2);
    uint8x8_t qg3 = quant_g(g3, gm3, si3, gr3);

    uint32_t pk0 = swar_pack8x3(vget_lane_u64(vreinterpret_u64_u8(qg0), 0)) & 0xFFFFFFU;
    uint32_t pk1 = swar_pack8x3(vget_lane_u64(vreinterpret_u64_u8(qg1), 0)) & 0xFFFFFFU;
    uint32_t pk2 = swar_pack8x3(vget_lane_u64(vreinterpret_u64_u8(qg2), 0)) & 0xFFFFFFU;
    uint32_t pk3 = swar_pack8x3(vget_lane_u64(vreinterpret_u64_u8(qg3), 0)) & 0xFFFFFFU;
    *(sraw_u64_ua *)(out32 + 8)  = (uint64_t)pk0 | ((uint64_t)pk1 << 24) | ((uint64_t)(pk2 & 0xFFFFU) << 48);
    *(sraw_u32_ua *)(out32 + 16) = (pk2 >> 16) | (pk3 << 8);

    uint8x16x2_t buf_tbl = { { vandq_u8(vextq_u8(xa0, xa1, 2), v_b0_mask), xa1 } };
    uint8x16_t v_7f = vdupq_n_u8(0x7FU);
    uint8x16_t va0 = vandq_u8(vorrq_u8(vshlq_u8(vqtbl2q_u8(buf_tbl, v_va_hi0), v_lsh),
                                       vshlq_u8(vqtbl2q_u8(buf_tbl, v_va_lo0), v_rsh)), v_7f);
    uint8x16_t va1 = vandq_u8(vorrq_u8(vshlq_u8(vqtbl2q_u8(buf_tbl, v_va_hi1), v_lsh),
                                       vshlq_u8(vqtbl2q_u8(buf_tbl, v_va_lo1), v_rsh)), v_7f);
    uint8x16x2_t va_tbl = { { va0, va1 } };
    uint8x16_t vmax_va = vdupq_n_u8(g_f5.max_va_sat[a_step]);
    uint8x16_t ad0 = vminq_u8(vqtbl2q_u8(va_tbl, vld1q_u8(g_f5.imin_gather[a_imin] + 0)),  vmax_va);
    uint8x16_t ad1 = vminq_u8(vqtbl2q_u8(va_tbl, vld1q_u8(g_f5.imin_gather[a_imin] + 16)), vmax_va);

    uint16x8_t v_amin = vdupq_n_u16(a_min_x2);
    uint16x8_t a0 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_low_u8(ad0)),  a_scale)), v_32768), 3), v_4095);
    uint16x8_t a1 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_high_u8(ad0)), a_scale)), v_32768), 3), v_4095);
    uint16x8_t a2 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_low_u8(ad1)),  a_scale)), v_32768), 3), v_4095);
    uint16x8_t a3 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_high_u8(ad1)), a_scale)), v_32768), 3), v_4095);

    uint16x8_t ga0, ga1, ga2, ga3;
    if (!swap_ab) {
        ga0 = vhaddq_u16(vextq_u16(vdupq_n_u16(vgetq_lane_u16(gr0, 0)), gr0, 7), gr0);
        ga1 = vhaddq_u16(vextq_u16(gr0, gr1, 7), gr1);
        ga2 = vhaddq_u16(vextq_u16(gr1, gr2, 7), gr2);
        ga3 = vhaddq_u16(vextq_u16(gr2, gr3, 7), gr3);
    } else {
        ga0 = vhaddq_u16(gr0, vextq_u16(gr0, gr1, 1));
        ga1 = vhaddq_u16(gr1, vextq_u16(gr1, gr2, 1));
        ga2 = vhaddq_u16(gr2, vextq_u16(gr2, gr3, 1));
        ga3 = vhaddq_u16(gr3, vextq_u16(gr3, vdupq_n_u16(vgetq_lane_u16(gr3, 7)), 1));
    }

    const int16x8_t v_2047  = vdupq_n_s16(2047);
    const int16x8_t v_m2048 = vdupq_n_s16(-2048);
    int16x8_t dc0 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a0), vreinterpretq_s16_u16(ga0)), v_2047), v_m2048);
    int16x8_t dc1 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a1), vreinterpretq_s16_u16(ga1)), v_2047), v_m2048);
    int16x8_t dc2 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a2), vreinterpretq_s16_u16(ga2)), v_2047), v_m2048);
    int16x8_t dc3 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a3), vreinterpretq_s16_u16(ga3)), v_2047), v_m2048);

    int16_t cm0 = vminvq_s16(vminq_s16(dc0, dc1)), cx0 = vmaxvq_s16(vmaxq_s16(dc0, dc1));
    int16_t cm1 = vminvq_s16(vminq_s16(dc2, dc3)), cx1 = vmaxvq_s16(vmaxq_s16(dc2, dc3));
    uint32_t csi0 = g_f5.c_step_idx[(uint32_t)(cx0 - cm0)];
    uint32_t csi1 = g_f5.c_step_idx[(uint32_t)(cx1 - cm1)];

    *(sraw_u32_ua *)(out32 + 20) = ((uint32_t)(((uint16_t)cm0 & 0xFFFU) | (csi0 << 12))) |
                                   ((uint32_t)(((uint16_t)cm1 & 0xFFFU) | (csi1 << 12)) << 16);

    const uint16x8_t v_8191 = vdupq_n_u16(8191U);
    auto quant_c16 = [&](int16x8_t d0, int16x8_t d1, int16_t cm, uint32_t csi) -> uint32_t {
        int16x8_t  v_cm = vdupq_n_s16(cm);
        uint16x8_t v_ch = vdupq_n_u16(g_f5.c_half[csi]);
        int16_t    r13  = g_f5.c_recip13[csi];
        int16x8_t  x0   = vreinterpretq_s16_u16(vshlq_n_u16(vminq_u16(vaddq_u16(vreinterpretq_u16_s16(vsubq_s16(d0, v_cm)), v_ch), v_8191), 2));
        int16x8_t  x1   = vreinterpretq_s16_u16(vshlq_n_u16(vminq_u16(vaddq_u16(vreinterpretq_u16_s16(vsubq_s16(d1, v_cm)), v_ch), v_8191), 2));
        uint8x8_t  q0   = vmovn_u16(vminq_u16(vreinterpretq_u16_s16(vqdmulhq_n_s16(x0, r13)), v_3));
        uint8x8_t  q1   = vmovn_u16(vminq_u16(vreinterpretq_u16_s16(vqdmulhq_n_s16(x1, r13)), v_3));
        uint32_t   lo   = swar_pack8x2(vget_lane_u64(vreinterpret_u64_u8(q0), 0));
        uint32_t   hi   = swar_pack8x2(vget_lane_u64(vreinterpret_u64_u8(q1), 0));
        return lo | (hi << 16);
    };

    *(sraw_u32_ua *)(out32 + 24) = quant_c16(dc0, dc1, cm0, csi0);
    *(sraw_u32_ua *)(out32 + 28) = quant_c16(dc2, dc3, cm1, csi1);
}

__attribute__((noinline))
static void fast_transcode_rdc5_row_neon(const uint8_t *src_row, uint8_t *dst_row, uint32_t cols_tile) {
    static const uint8_t kVbHiIdx[16] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 28, 29, 255 };
    static const uint8_t kB0Mask[16]  = { 1, 255,255,255,255,255,255,255,255,255,255,255,255,255,255,255 };
    static const uint8_t kVaHi0[16]   = { 0, 1, 2, 3, 4, 5, 6, 7,   7,  8,  9, 10, 11, 12, 13, 14 };
    static const uint8_t kVaLo0[16]   = { 1, 2, 3, 4, 5, 6, 255,255, 8, 9, 10, 11, 12, 13, 255,255 };
    static const uint8_t kVaHi1[16]   = { 14, 15, 18, 19, 20, 21, 22, 23,  23, 24, 25, 26, 27, 30, 31, 255 };
    static const uint8_t kVaLo1[16]   = { 15, 18, 19, 20, 21, 22, 255,255, 24, 25, 26, 27, 30, 31, 255,255 };
    static const int8_t  kVaLsh[16]   = {  6,  5,  4,  3,  2,  1,  0, -1,   6,  5,  4,  3,  2,  1,  0, -1 };
    static const int8_t  kVaRsh[16]   = { -2, -3, -4, -5, -6, -7,  0,  0,  -2, -3, -4, -5, -6, -7,  0,  0 };

    const uint8x16_t v_vb_hi   = vld1q_u8(kVbHiIdx);
    const uint8x16_t v_b0_mask = vld1q_u8(kB0Mask);
    const uint8x16_t v_va_hi0  = vld1q_u8(kVaHi0);
    const uint8x16_t v_va_lo0  = vld1q_u8(kVaLo0);
    const uint8x16_t v_va_hi1  = vld1q_u8(kVaHi1);
    const uint8x16_t v_va_lo1  = vld1q_u8(kVaLo1);
    const int8x16_t  v_lsh     = vld1q_s8(kVaLsh);
    const int8x16_t  v_rsh     = vld1q_s8(kVaRsh);

    for (uint32_t ct = 0; ct < cols_tile; ++ct) {
        const uint8_t *tile = src_row + (uint64_t)ct * 128ULL;
        uint8_t       *out  = dst_row + (uint64_t)ct * 64ULL;

        uint32x4_t t0 = vld1q_u32((const uint32_t *)(tile + 0));
        uint32x4_t t1 = vld1q_u32((const uint32_t *)(tile + 16));
        uint32x4_t t2 = vld1q_u32((const uint32_t *)(tile + 32));
        uint32x4_t t3 = vld1q_u32((const uint32_t *)(tile + 48));
        uint32x4_t t4 = vld1q_u32((const uint32_t *)(tile + 64));
        uint32x4_t t5 = vld1q_u32((const uint32_t *)(tile + 80));
        uint32x4_t t6 = vld1q_u32((const uint32_t *)(tile + 96));
        uint32x4_t t7 = vld1q_u32((const uint32_t *)(tile + 112));

        uint64_t w_ev = vgetq_lane_u64(vreinterpretq_u64_u32(t0), 0);
        uint64_t w_od = vgetq_lane_u64(vreinterpretq_u64_u32(t0), 1);

        uint64x2_t ev01 = vuzp1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t1));
        uint64x2_t od01 = vuzp2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t1));
        uint64x2_t ev23 = vuzp1q_u64(vreinterpretq_u64_u32(t2), vreinterpretq_u64_u32(t3));
        uint64x2_t od23 = vuzp2q_u64(vreinterpretq_u64_u32(t2), vreinterpretq_u64_u32(t3));
        uint64x2_t ev45 = vuzp1q_u64(vreinterpretq_u64_u32(t4), vreinterpretq_u64_u32(t5));
        uint64x2_t od45 = vuzp2q_u64(vreinterpretq_u64_u32(t4), vreinterpretq_u64_u32(t5));
        uint64x2_t ev67 = vuzp1q_u64(vreinterpretq_u64_u32(t6), vreinterpretq_u64_u32(t7));
        uint64x2_t od67 = vuzp2q_u64(vreinterpretq_u64_u32(t6), vreinterpretq_u64_u32(t7));

        uint8x16_t ea0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(ev01), vreinterpretq_u32_u64(ev23))));
        uint8x16_t eb0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(ev01), vreinterpretq_u32_u64(ev23))));
        uint8x16_t oa0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(od01), vreinterpretq_u32_u64(od23))));
        uint8x16_t ob0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(od01), vreinterpretq_u32_u64(od23))));
        uint8x16_t ea1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(ev45), vreinterpretq_u32_u64(ev67))));
        uint8x16_t eb1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(ev45), vreinterpretq_u32_u64(ev67))));
        uint8x16_t oa1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(od45), vreinterpretq_u32_u64(od67))));
        uint8x16_t ob1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(od45), vreinterpretq_u32_u64(od67))));

        encode_rdc5_half_fast_neon(w_ev, ea0, eb0, ea1, eb1, v_vb_hi, v_b0_mask, v_va_hi0, v_va_lo0, v_va_hi1, v_va_lo1, v_lsh, v_rsh, 0, out + 0);
        encode_rdc5_half_fast_neon(w_od, oa0, ob0, oa1, ob1, v_vb_hi, v_b0_mask, v_va_hi0, v_va_lo0, v_va_hi1, v_va_lo1, v_lsh, v_rsh, 1, out + 32);
    }
}

__attribute__((noinline))
static void fast_transcode_row_neon(const uint8_t *src_row, uint8_t *dst_row, uint32_t cols_tile) {
    static const uint8_t kA0Idx[16]   = { 0, 1, 2, 3, 4, 5, 6, 7,   7, 8,  9, 10, 11, 12, 13, 14 };
    static const uint8_t kA1Idx[16]   = { 0, 1, 2, 3, 4, 5, 6, 7,   7, 8,  9, 10, 11, 14, 15, 255 };
    static const int8_t  kAShift[16]  = { 7, 6, 5, 4, 3, 2, 1, 0,   7, 6,  5,  4,  3,  2,  1,  0 };
    static const uint8_t kVbHiIdx[16] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 28, 29, 255 };

    const uint8x16_t v_a0_idx = vld1q_u8(kA0Idx);
    const uint8x16_t v_a1_idx = vld1q_u8(kA1Idx);
    const int8x16_t  v_a_sh   = vld1q_s8(kAShift);
    const uint8x16_t v_vb_hi  = vld1q_u8(kVbHiIdx);
    const uint8x16_t v_08     = vdupq_n_u8(8U);
    const uint8x16_t v_f0     = vdupq_n_u8(0xF0U);

    for (uint32_t ct = 0; ct < cols_tile; ++ct) {
        const uint8_t *tile = src_row + (uint64_t)ct * 128ULL;
        uint8_t       *out  = dst_row + (uint64_t)ct * 60ULL;

        // 1. 4x 256-bit paired LDP Q burst reads (optimal AXI4 burst on MT_NORMAL_NC /dev/mem)
        uint32x4_t t0 = vld1q_u32((const uint32_t *)(tile + 0));
        uint32x4_t t1 = vld1q_u32((const uint32_t *)(tile + 16));
        uint32x4_t t2 = vld1q_u32((const uint32_t *)(tile + 32));
        uint32x4_t t3 = vld1q_u32((const uint32_t *)(tile + 48));
        uint32x4_t t4 = vld1q_u32((const uint32_t *)(tile + 64));
        uint32x4_t t5 = vld1q_u32((const uint32_t *)(tile + 80));
        uint32x4_t t6 = vld1q_u32((const uint32_t *)(tile + 96));
        uint32x4_t t7 = vld1q_u32((const uint32_t *)(tile + 112));

        // 2. 6-byte headers directly from register t0 (even @ out+0, odd @ out+30)
        uint64_t w_ev = vgetq_lane_u64(vreinterpretq_u64_u32(t0), 0);
        uint64_t w_od = vgetq_lane_u64(vreinterpretq_u64_u32(t0), 1);
        *(sraw_u32_ua *)(out + 0)  = (uint32_t)(w_ev >> 40);
        *(sraw_u32_ua *)(out + 3)  = ((uint32_t)w_ev) >> 8;
        *(sraw_u32_ua *)(out + 30) = (uint32_t)(w_od >> 40);
        *(sraw_u32_ua *)(out + 33) = ((uint32_t)w_od) >> 8;
        __asm__ volatile("" ::: "memory");

        // 3. In-register deinterleave + byte-swap
        uint64x2_t ev01 = vuzp1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t1));
        uint64x2_t od01 = vuzp2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t1));
        uint64x2_t ev23 = vuzp1q_u64(vreinterpretq_u64_u32(t2), vreinterpretq_u64_u32(t3));
        uint64x2_t od23 = vuzp2q_u64(vreinterpretq_u64_u32(t2), vreinterpretq_u64_u32(t3));
        uint64x2_t ev45 = vuzp1q_u64(vreinterpretq_u64_u32(t4), vreinterpretq_u64_u32(t5));
        uint64x2_t od45 = vuzp2q_u64(vreinterpretq_u64_u32(t4), vreinterpretq_u64_u32(t5));
        uint64x2_t ev67 = vuzp1q_u64(vreinterpretq_u64_u32(t6), vreinterpretq_u64_u32(t7));
        uint64x2_t od67 = vuzp2q_u64(vreinterpretq_u64_u32(t6), vreinterpretq_u64_u32(t7));

        uint8x16_t ea0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(ev01), vreinterpretq_u32_u64(ev23))));
        uint8x16_t eb0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(ev01), vreinterpretq_u32_u64(ev23))));
        uint8x16_t oa0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(od01), vreinterpretq_u32_u64(od23))));
        uint8x16_t ob0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(od01), vreinterpretq_u32_u64(od23))));

        uint8x16_t ea1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(ev45), vreinterpretq_u32_u64(ev67))));
        uint8x16_t eb1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(ev45), vreinterpretq_u32_u64(ev67))));
        uint8x16_t oa1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(od45), vreinterpretq_u32_u64(od67))));
        uint8x16_t ob1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(od45), vreinterpretq_u32_u64(od67))));

        // 4. ALL 31 Green deltas vb[0..30] at FULL rounded 4-bit (16 instructions total for BOTH halves!)
        uint8x16x2_t ev_ba1 = { { eb1, ea1 } };
        uint8x16x2_t od_ba1 = { { ob1, oa1 } };
        uint8x16_t ev_vb0 = vqaddq_u8(vextq_u8(eb0, eb1, 3), v_08);
        uint8x16_t ev_vb1 = vqaddq_u8(vqtbl2q_u8(ev_ba1, v_vb_hi), v_08);
        uint8x16_t od_vb0 = vqaddq_u8(vextq_u8(ob0, ob1, 3), v_08);
        uint8x16_t od_vb1 = vqaddq_u8(vqtbl2q_u8(od_ba1, v_vb_hi), v_08);

        uint8x16_t ev_g16 = vsriq_n_u8(vandq_u8(vuzp2q_u8(ev_vb0, ev_vb1), v_f0), vuzp1q_u8(ev_vb0, ev_vb1), 4);
        uint8x16_t od_g16 = vsriq_n_u8(vandq_u8(vuzp2q_u8(od_vb0, od_vb1), v_f0), vuzp1q_u8(od_vb0, od_vb1), 4);
        vst1q_u8(out + 6,  ev_g16);
        vst1q_u8(out + 36, od_g16);

        // 5. Red/Blue va[0..30] -> single-TBL top-2-bit extract (19 instructions total for BOTH halves!)
        uint8x16_t ev_b01 = vextq_u8(ea0, ea1, 2);
        uint8x16_t od_b01 = vextq_u8(oa0, oa1, 2);

        uint8x16_t ev_qa0 = vshrq_n_u8(vshlq_u8(vqtbl1q_u8(ev_b01, v_a0_idx), v_a_sh), 6);
        uint8x16_t ev_qa1 = vshrq_n_u8(vshlq_u8(vqtbl1q_u8(ea1,    v_a1_idx), v_a_sh), 6);
        uint8x16_t od_qa0 = vshrq_n_u8(vshlq_u8(vqtbl1q_u8(od_b01, v_a0_idx), v_a_sh), 6);
        uint8x16_t od_qa1 = vshrq_n_u8(vshlq_u8(vqtbl1q_u8(oa1,    v_a1_idx), v_a_sh), 6);

        uint8x16_t ev_ap  = vsliq_n_u8(vuzp1q_u8(ev_qa0, ev_qa1), vuzp2q_u8(ev_qa0, ev_qa1), 2);
        uint8x16_t od_ap  = vsliq_n_u8(vuzp1q_u8(od_qa0, od_qa1), vuzp2q_u8(od_qa0, od_qa1), 2);
        uint8x16_t a_both = vsliq_n_u8(vuzp1q_u8(ev_ap,  od_ap),  vuzp2q_u8(ev_ap,  od_ap),  4);
        vst1_u8(out + 22, vget_low_u8(a_both));
        vst1_u8(out + 52, vget_high_u8(a_both));
    }
}

// ---------- RDC7 (SRAW LT v3, raw_fmt = 7, VBR ~28 B / 64x2 tile) 4-Core ARM64 NEON Sub-Range + C-G Encoder ----------
static inline int32_t  sraw_abs32(int32_t v) { return (v < 0) ? -v : v; }
static inline uint32_t sraw_min_u32(uint32_t a, uint32_t b) { return (a < b) ? a : b; }
static inline int16_t  sraw_min_i16(int16_t a, int16_t b) { return (a < b) ? a : b; }
static inline int16_t  sraw_max_i16(int16_t a, int16_t b) { return (a > b) ? a : b; }
static inline int32_t  sraw_clamp_i32(int32_t v, int32_t lo, int32_t hi) { return (v < lo) ? lo : ((v > hi) ? hi : v); }

static inline void rdc7_write_u24_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
}

static inline uint32_t rdc7_pack32x1_v(uint8x16_t q0, uint8x16_t q1, uint8x16_t bm, uint8x16_t one) {
    uint8x16_t m0  = vandq_u8(vtstq_u8(q0, one), bm);
    uint8x16_t m1  = vandq_u8(vtstq_u8(q1, one), bm);
    uint8x16_t p01 = vpaddq_u8(m0, m1);
    uint8x16_t p2  = vpaddq_u8(p01, p01);
    uint8x16_t p3  = vpaddq_u8(p2, p2);
    return vgetq_lane_u32(vreinterpretq_u32_u8(p3), 0);
}

static inline uint32_t rdc7_pack32x1(uint8x16_t q0, uint8x16_t q1) {
    static const uint8_t kBM[16] = { 1,2,4,8,16,32,64,128, 1,2,4,8,16,32,64,128 };
    return rdc7_pack32x1_v(q0, q1, vld1q_u8(kBM), vdupq_n_u8(1));
}

static inline uint64_t rdc7_pack32x2(uint8x16_t q0, uint8x16_t q1) {
    uint64_t p0 = swar_pack8x2(vgetq_lane_u64(vreinterpretq_u64_u8(q0), 0) & 0x0303030303030303ULL);
    uint64_t p1 = swar_pack8x2(vgetq_lane_u64(vreinterpretq_u64_u8(q0), 1) & 0x0303030303030303ULL);
    uint64_t p2 = swar_pack8x2(vgetq_lane_u64(vreinterpretq_u64_u8(q1), 0) & 0x0303030303030303ULL);
    uint64_t p3 = swar_pack8x2(vgetq_lane_u64(vreinterpretq_u64_u8(q1), 1) & 0x0303030303030303ULL);
    return p0 | (p1 << 16) | (p2 << 32) | (p3 << 48);
}

static inline void rdc7_pack32x3(uint8x16_t q0, uint8x16_t q1, uint8_t out12[12]) {
    uint32_t p0 = swar_pack8x3(vgetq_lane_u64(vreinterpretq_u64_u8(q0), 0) & 0x0707070707070707ULL) & 0xFFFFFFU;
    uint32_t p1 = swar_pack8x3(vgetq_lane_u64(vreinterpretq_u64_u8(q0), 1) & 0x0707070707070707ULL) & 0xFFFFFFU;
    uint32_t p2 = swar_pack8x3(vgetq_lane_u64(vreinterpretq_u64_u8(q1), 0) & 0x0707070707070707ULL) & 0xFFFFFFU;
    uint32_t p3 = swar_pack8x3(vgetq_lane_u64(vreinterpretq_u64_u8(q1), 1) & 0x0707070707070707ULL) & 0xFFFFFFU;
    *(sraw_u64_ua *)(out12 + 0) = (uint64_t)p0 | ((uint64_t)p1 << 24) | ((uint64_t)(p2 & 0xFFFFU) << 48);
    *(sraw_u32_ua *)(out12 + 8) = (p2 >> 16) | (p3 << 8);
}

__attribute__((noinline))
static uint32_t encode_rdc7_slow_half_neon(
    uint32_t b_step, uint32_t b_b14, uint32_t b_imin, uint16_t b_sc,
    uint32_t a_step, uint32_t a_b14, uint32_t a_imin, uint16_t a_sc,
    uint8x16_t vb0, uint8x16_t vb1, uint8x16_t b01, uint8x16_t xa1,
    int swap_ab, int deep_sh, uint32_t b_sub_sh, uint32_t b_span_x2,
    uint8_t *out)
{
    static const uint8_t kA0Idx[16]    = { 0, 1, 2, 3, 4, 5, 6, 7,   7,  8,  9, 10, 11, 12, 13, 14 };
    static const uint8_t kA1Idx[16]    = { 0, 1, 2, 3, 4, 5, 6, 7,   7,  8,  9, 10, 11, 14, 15, 255 };
    static const uint8_t kVaLo0[16]    = { 1, 2, 3, 4, 5, 6, 255,255, 8, 9, 10, 11, 12, 13, 255,255 };
    static const uint8_t kVaLo1_1r[16] = { 1, 2, 3, 4, 5, 6, 255,255, 8, 9, 10, 11, 14, 15, 255,255 };
    static const int8_t  kVaLsh[16]    = {  6,  5,  4,  3,  2,  1,  0, -1,   6,  5,  4,  3,  2,  1,  0, -1 };
    static const int8_t  kVaRsh[16]    = { -2, -3, -4, -5, -6, -7,  0,  0,  -2, -3, -4, -5, -6, -7,  0,  0 };

    const uint16x8_t v_32768 = vdupq_n_u16(32768U);
    const uint16x8_t v_4095  = vdupq_n_u16(4095U);
    const uint16x8_t v_7     = vdupq_n_u16(7U);
    const uint16x8_t v_3     = vdupq_n_u16(3U);

    uint32_t b_mode;
    if (b_span_x2 <= (deep_sh ? 600U : 260U))         b_mode = 0U;
    else if (b_span_x2 <= (deep_sh ? 3100U : 2100U))  b_mode = 1U;
    else if (b_span_x2 <= (deep_sh ? 6200U : 4200U))  b_mode = 2U;
    else if (b_span_x2 <= (deep_sh ? 11000U : 8200U)) b_mode = 3U;
    else                                              b_mode = 5U;

    // 1. Unpack true Green gt0..gt3 ONCE in NEON registers
    uint8x16x2_t vb_raw_tbl = { { vb0, vb1 } };
    uint8x16_t vmax_vb_s    = vdupq_n_u8(g_f5.max_vb_sat[b_step]);
    uint8x16_t gt_d0 = vminq_u8(vqtbl2q_u8(vb_raw_tbl, vld1q_u8(g_f5.imin_gather[b_imin] + 0)),  vmax_vb_s);
    uint8x16_t gt_d1 = vminq_u8(vqtbl2q_u8(vb_raw_tbl, vld1q_u8(g_f5.imin_gather[b_imin] + 16)), vmax_vb_s);
    uint16x8_t v_bmin_t = vdupq_n_u16((uint16_t)(b_b14 << 1));
    uint16x8_t gt0 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_low_u8(gt_d0)),  b_sc)), v_32768), 3), v_4095);
    uint16x8_t gt1 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_high_u8(gt_d0)), b_sc)), v_32768), 3), v_4095);
    uint16x8_t gt2 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_low_u8(gt_d1)),  b_sc)), v_32768), 3), v_4095);
    uint16x8_t gt3 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_high_u8(gt_d1)), b_sc)), v_32768), 3), v_4095);

    uint32_t pos = 1U;
    uint16x8_t gr0, gr1, gr2, gr3;
    int have_gr_rec = 0;
    uint16_t flat_b12 = 0U;

    if (b_mode == 0U) {
        b_sub_sh = 0U;
        uint32_t sum_vb = (uint32_t)vaddlvq_u8(vb0) + (uint32_t)vaddlvq_u8(vb1);
        uint32_t b_mean_b14 = sraw_min_u32(16383U, b_b14 + ((((sum_vb + 16U) >> 5) * b_sc + 1U) >> 1));
        *(sraw_u16_ua *)(out + pos) = (uint16_t)b_mean_b14;
        flat_b12 = (uint16_t)sraw_min_u32(4095U, (b_mean_b14 + 2U) >> 2);
        pos += 2U;
    } else if (b_mode <= 3U) {
        uint8x16_t sb0 = vb0, sb1 = vb1;
        if (b_sub_sh != 0U) {
            int8x16_t vsh_b = vdupq_n_s8((int8_t)b_sub_sh);
            sb0 = vshlq_u8(vb0, vsh_b);
            sb1 = vshlq_u8(vb1, vsh_b);
        }
        uint32_t bh = (b_imin & 31U) | ((b_b14 & 0x3FFFU) << 5) | ((b_step & 0xFU) << 19) | ((b_sub_sh & 1U) << 23);
        rdc7_write_u24_le(out + pos, bh);
        pos += 3U;
        if (b_mode == 1U) {
            *(sraw_u32_ua *)(out + pos) = rdc7_pack32x1(vshrq_n_u8(sb0, 7), vshrq_n_u8(sb1, 7));
            pos += 4U;
        } else if (b_mode == 2U) {
            *(sraw_u64_ua *)(out + pos) = rdc7_pack32x2(vshrq_n_u8(sb0, 6), vshrq_n_u8(sb1, 6));
            pos += 8U;
        } else {
            rdc7_pack32x3(vshrq_n_u8(sb0, 5), vshrq_n_u8(sb1, 5), out + pos);
            pos += 12U;
        }
    } else {
        b_sub_sh = 0U;
        b_mode   = 5U;
        uint16_t gm0 = vminvq_u16(gt0), gx0 = vmaxvq_u16(gt0);
        uint16_t gm1 = vminvq_u16(gt1), gx1 = vmaxvq_u16(gt1);
        uint16_t gm2 = vminvq_u16(gt2), gx2 = vmaxvq_u16(gt2);
        uint16_t gm3 = vminvq_u16(gt3), gx3 = vmaxvq_u16(gt3);
        uint32_t si0 = g_f5.g_step_idx[gx0 - gm0], si1 = g_f5.g_step_idx[gx1 - gm1];
        uint32_t si2 = g_f5.g_step_idx[gx2 - gm2], si3 = g_f5.g_step_idx[gx3 - gm3];
        *(sraw_u64_ua *)(out + pos) = ((uint64_t)((gm0 & 0xFFFU) | (si0 << 12))) |
                                      ((uint64_t)((gm1 & 0xFFFU) | (si1 << 12)) << 16) |
                                      ((uint64_t)((gm2 & 0xFFFU) | (si2 << 12)) << 32) |
                                      ((uint64_t)((gm3 & 0xFFFU) | (si3 << 12)) << 48);
        auto quant_g = [&](uint16x8_t gv, uint16_t gm, uint32_t si, uint16x8_t &out_rec) -> uint8x8_t {
            uint16_t st = (uint16_t)kRdc5GStep7Tbl[si];
            int16x8_t x4 = vreinterpretq_s16_u16(vshlq_n_u16(vaddq_u16(vsubq_u16(gv, vdupq_n_u16(gm)), vdupq_n_u16(g_f5.g_half[si])), 2));
            uint16x8_t qv = vminq_u16(vreinterpretq_u16_s16(vqdmulhq_n_s16(x4, g_f5.g_recip13[si])), v_7);
            out_rec = vminq_u16(vaddq_u16(vdupq_n_u16(gm), vmulq_n_u16(qv, st)), v_4095);
            return vmovn_u16(qv);
        };
        uint8x8_t qg0 = quant_g(gt0, gm0, si0, gr0);
        uint8x8_t qg1 = quant_g(gt1, gm1, si1, gr1);
        uint8x8_t qg2 = quant_g(gt2, gm2, si2, gr2);
        uint8x8_t qg3 = quant_g(gt3, gm3, si3, gr3);
        rdc7_pack32x3(vcombine_u8(qg0, qg1), vcombine_u8(qg2, qg3), out + pos + 8U);
        pos += 20U;
        have_gr_rec = 1;
    }

    // 2. Unpack full 7-bit Red/Blue va0..va1 via 1-register TBL & compute C - G
    const uint8x16_t v_7f = vdupq_n_u8(0x7FU);
    int8x16_t vl = vld1q_s8(kVaLsh), vr = vld1q_s8(kVaRsh);
    uint8x16_t va0 = vandq_u8(vorrq_u8(vshlq_u8(vqtbl1q_u8(b01, vld1q_u8(kA0Idx)), vl),
                                       vshlq_u8(vqtbl1q_u8(b01, vld1q_u8(kVaLo0)), vr)), v_7f);
    uint8x16_t va1 = vandq_u8(vorrq_u8(vshlq_u8(vqtbl1q_u8(xa1, vld1q_u8(kA1Idx)), vl),
                                       vshlq_u8(vqtbl1q_u8(xa1, vld1q_u8(kVaLo1_1r)), vr)), v_7f);

    uint8x16x2_t va_tbl = { { va0, va1 } };
    uint8x16_t vmax_va  = vdupq_n_u8(g_f5.max_va_sat[a_step]);
    uint8x16_t ad0 = vminq_u8(vqtbl2q_u8(va_tbl, vld1q_u8(g_f5.imin_gather[a_imin] + 0)),  vmax_va);
    uint8x16_t ad1 = vminq_u8(vqtbl2q_u8(va_tbl, vld1q_u8(g_f5.imin_gather[a_imin] + 16)), vmax_va);
    uint16x8_t v_amin = vdupq_n_u16((uint16_t)(a_b14 << 1));
    uint16x8_t a0 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_low_u8(ad0)),  a_sc)), v_32768), 3), v_4095);
    uint16x8_t a1 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_high_u8(ad0)), a_sc)), v_32768), 3), v_4095);
    uint16x8_t a2 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_low_u8(ad1)),  a_sc)), v_32768), 3), v_4095);
    uint16x8_t a3 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_amin, vmulq_n_u16(vmovl_u8(vget_high_u8(ad1)), a_sc)), v_32768), 3), v_4095);

    uint16x8_t gat0, gat1, gat2, gat3;
    if (!swap_ab) {
        gat0 = vhaddq_u16(vextq_u16(vdupq_n_u16(vgetq_lane_u16(gt0, 0)), gt0, 7), gt0);
        gat1 = vhaddq_u16(vextq_u16(gt0, gt1, 7), gt1);
        gat2 = vhaddq_u16(vextq_u16(gt1, gt2, 7), gt2);
        gat3 = vhaddq_u16(vextq_u16(gt2, gt3, 7), gt3);
    } else {
        gat0 = vhaddq_u16(gt0, vextq_u16(gt0, gt1, 1));
        gat1 = vhaddq_u16(gt1, vextq_u16(gt1, gt2, 1));
        gat2 = vhaddq_u16(gt2, vextq_u16(gt2, gt3, 1));
        gat3 = vhaddq_u16(gt3, vextq_u16(gt3, vdupq_n_u16(vgetq_lane_u16(gt3, 7)), 1));
    }

    const int16x8_t v_2047  = vdupq_n_s16(2047);
    const int16x8_t v_m2048 = vdupq_n_s16(-2048);
    int16x8_t dc0 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a0), vreinterpretq_s16_u16(gat0)), v_2047), v_m2048);
    int16x8_t dc1 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a1), vreinterpretq_s16_u16(gat1)), v_2047), v_m2048);
    int16x8_t dc2 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a2), vreinterpretq_s16_u16(gat2)), v_2047), v_m2048);
    int16x8_t dc3 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a3), vreinterpretq_s16_u16(gat3)), v_2047), v_m2048);

    {
        const int16x8_t cthr = vdupq_n_s16(deep_sh ? 140 : 72);
        auto core8 = [&](int16x8_t prev, int16x8_t cur, int16x8_t nxt) -> int16x8_t {
            int16x8_t L = vextq_s16(prev, cur, 7), R = vextq_s16(cur, nxt, 1);
            uint16x8_t ok = vandq_u16(vcleq_s16(vabdq_s16(cur, L), cthr), vcleq_s16(vabdq_s16(cur, R), cthr));
            return vbslq_s16(ok, vrhaddq_s16(cur, vrhaddq_s16(L, R)), cur);
        };
        int16x8_t c0 = core8(vdupq_n_s16(vgetq_lane_s16(dc0, 0)), dc0, dc1);
        int16x8_t c1 = core8(dc0, dc1, dc2);
        int16x8_t c2 = core8(dc1, dc2, dc3);
        int16x8_t c3 = core8(dc2, dc3, vdupq_n_s16(vgetq_lane_s16(dc3, 7)));
        dc0 = c0; dc1 = c1; dc2 = c2; dc3 = c3;
    }

    uint32_t cg_flat = deep_sh ? 160U : 72U;
    uint32_t cg_ramp = deep_sh ? 230U : 116U;
    uint32_t cg_1bit = deep_sh ? 320U : 180U;
    int16_t cm0 = vminvq_s16(vminq_s16(dc0, dc1)), cx0 = vmaxvq_s16(vmaxq_s16(dc0, dc1));
    int16_t cm1 = vminvq_s16(vminq_s16(dc2, dc3)), cx1 = vmaxvq_s16(vmaxq_s16(dc2, dc3));
    uint32_t tot_span = (uint32_t)(sraw_max_i16(cx0, cx1) - sraw_min_i16(cm0, cm1));
    uint32_t max_sub  = (uint32_t)sraw_max_i16((int16_t)(cx0 - cm0), (int16_t)(cx1 - cm1));

    if (tot_span > cg_flat && max_sub > cg_ramp) {
        if (!have_gr_rec) {
            if (b_mode == 0U) {
                gr0 = gr1 = gr2 = gr3 = vdupq_n_u16(flat_b12);
            } else {
                int8x16_t vsh_b  = vdupq_n_s8((int8_t)b_sub_sh);
                int8x16_t unsh_b = vdupq_n_s8(-(int8_t)b_sub_sh);
                uint8x16_t sb0 = vshlq_u8(vb0, vsh_b), sb1 = vshlq_u8(vb1, vsh_b);
                uint8x16_t rvb0, rvb1;
                if (b_mode == 1U)      { uint8x16_t h = vdupq_n_u8(64U), m = vdupq_n_u8(0x80U); rvb0 = vorrq_u8(vandq_u8(sb0, m), h); rvb1 = vorrq_u8(vandq_u8(sb1, m), h); }
                else if (b_mode == 2U) { uint8x16_t h = vdupq_n_u8(32U), m = vdupq_n_u8(0xC0U); rvb0 = vorrq_u8(vandq_u8(sb0, m), h); rvb1 = vorrq_u8(vandq_u8(sb1, m), h); }
                else                   { uint8x16_t h = vdupq_n_u8(16U), m = vdupq_n_u8(0xE0U); rvb0 = vorrq_u8(vandq_u8(sb0, m), h); rvb1 = vorrq_u8(vandq_u8(sb1, m), h); }
                rvb0 = vshlq_u8(rvb0, unsh_b);
                rvb1 = vsetq_lane_u8(0U, vshlq_u8(rvb1, unsh_b), 15);
                uint8x16x2_t rvb_tbl = { { rvb0, rvb1 } };
                uint8x16_t rg0 = vminq_u8(vqtbl2q_u8(rvb_tbl, vld1q_u8(g_f5.imin_gather[b_imin] + 0)),  vmax_vb_s);
                uint8x16_t rg1 = vminq_u8(vqtbl2q_u8(rvb_tbl, vld1q_u8(g_f5.imin_gather[b_imin] + 16)), vmax_vb_s);
                gr0 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_low_u8(rg0)),  b_sc)), v_32768), 3), v_4095);
                gr1 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_high_u8(rg0)), b_sc)), v_32768), 3), v_4095);
                gr2 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_low_u8(rg1)),  b_sc)), v_32768), 3), v_4095);
                gr3 = vminq_u16(vrshrq_n_u16(vminq_u16(vqaddq_u16(v_bmin_t, vmulq_n_u16(vmovl_u8(vget_high_u8(rg1)), b_sc)), v_32768), 3), v_4095);
            }
        }
        uint16x8_t gar0, gar1, gar2, gar3;
        if (!swap_ab) {
            gar0 = vhaddq_u16(vextq_u16(vdupq_n_u16(vgetq_lane_u16(gr0, 0)), gr0, 7), gr0);
            gar1 = vhaddq_u16(vextq_u16(gr0, gr1, 7), gr1);
            gar2 = vhaddq_u16(vextq_u16(gr1, gr2, 7), gr2);
            gar3 = vhaddq_u16(vextq_u16(gr2, gr3, 7), gr3);
        } else {
            gar0 = vhaddq_u16(gr0, vextq_u16(gr0, gr1, 1));
            gar1 = vhaddq_u16(gr1, vextq_u16(gr1, gr2, 1));
            gar2 = vhaddq_u16(gr2, vextq_u16(gr2, gr3, 1));
            gar3 = vhaddq_u16(gr3, vextq_u16(gr3, vdupq_n_u16(vgetq_lane_u16(gr3, 7)), 1));
        }
        dc0 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a0), vreinterpretq_s16_u16(gar0)), v_2047), v_m2048);
        dc1 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a1), vreinterpretq_s16_u16(gar1)), v_2047), v_m2048);
        dc2 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a2), vreinterpretq_s16_u16(gar2)), v_2047), v_m2048);
        dc3 = vmaxq_s16(vminq_s16(vsubq_s16(vreinterpretq_s16_u16(a3), vreinterpretq_s16_u16(gar3)), v_2047), v_m2048);
        const int16x8_t cthr2 = vdupq_n_s16(deep_sh ? 150 : 84);
        auto core8b = [&](int16x8_t prev, int16x8_t cur, int16x8_t nxt) -> int16x8_t {
            int16x8_t L = vextq_s16(prev, cur, 7), R = vextq_s16(cur, nxt, 1);
            uint16x8_t ok = vandq_u16(vcleq_s16(vabdq_s16(cur, L), cthr2), vcleq_s16(vabdq_s16(cur, R), cthr2));
            return vbslq_s16(ok, vrhaddq_s16(cur, vrhaddq_s16(L, R)), cur);
        };
        int16x8_t c0b = core8b(vdupq_n_s16(vgetq_lane_s16(dc0, 0)), dc0, dc1);
        int16x8_t c1b = core8b(dc0, dc1, dc2);
        int16x8_t c2b = core8b(dc1, dc2, dc3);
        int16x8_t c3b = core8b(dc2, dc3, vdupq_n_s16(vgetq_lane_s16(dc3, 7)));
        dc0 = c0b; dc1 = c1b; dc2 = c2b; dc3 = c3b;
        cm0 = vminvq_s16(vminq_s16(dc0, dc1)); cx0 = vmaxvq_s16(vmaxq_s16(dc0, dc1));
        cm1 = vminvq_s16(vminq_s16(dc2, dc3)); cx1 = vmaxvq_s16(vmaxq_s16(dc2, dc3));
        tot_span = (uint32_t)(sraw_max_i16(cx0, cx1) - sraw_min_i16(cm0, cm1));
        max_sub  = (uint32_t)sraw_max_i16((int16_t)(cx0 - cm0), (int16_t)(cx1 - cm1));
    }

    uint32_t c_mode = 0U;
    if (tot_span <= cg_flat) {
        c_mode = 0U;
        int32_t sum_dc = vaddlvq_s16(dc0) + vaddlvq_s16(dc1) + vaddlvq_s16(dc2) + vaddlvq_s16(dc3);
        int16_t mean_dc = (int16_t)((sum_dc >= 0) ? ((sum_dc + 16) >> 5) : ((sum_dc - 16) >> 5));
        *(sraw_u16_ua *)(out + pos) = (uint16_t)mean_dc;
        pos += 2U;
    } else if (max_sub <= cg_ramp) {
        c_mode = 1U;
        int32_t sL = vaddlvq_s16(dc0) + vaddlvq_s16(dc1);
        int32_t sR = vaddlvq_s16(dc2) + vaddlvq_s16(dc3);
        int32_t mL = sraw_clamp_i32((sL >= 0) ? ((sL + 8) >> 4) : ((sL - 8) >> 4), -2048, 2047);
        int32_t mR = sraw_clamp_i32((sR >= 0) ? ((sR + 8) >> 4) : ((sR - 8) >> 4), -2048, 2047);
        rdc7_write_u24_le(out + pos, ((uint32_t)mL & 0xFFFU) | (((uint32_t)mR & 0xFFFU) << 12));
        pos += 3U;
    } else if (tot_span <= cg_1bit) {
        c_mode = 2U;
        int16_t cm = sraw_min_i16(cm0, cm1);
        uint32_t csi = g_f5.c1_step_idx[tot_span < 4096U ? tot_span : 4095U];
        *(sraw_u16_ua *)(out + pos) = (uint16_t)(((uint16_t)cm & 0xFFFU) | (csi << 12));
        int16x8_t thr = vdupq_n_s16((int16_t)(cm + (kRdc7CStep1Tbl[csi] >> 1)));
        uint8x16_t q01 = vcombine_u8(vmovn_u16(vcgtq_s16(dc0, thr)), vmovn_u16(vcgtq_s16(dc1, thr)));
        uint8x16_t q23 = vcombine_u8(vmovn_u16(vcgtq_s16(dc2, thr)), vmovn_u16(vcgtq_s16(dc3, thr)));
        *(sraw_u32_ua *)(out + pos + 2U) = rdc7_pack32x1(q01, q23);
        pos += 6U;
    } else {
        c_mode = 3U;
        uint32_t sp0 = (uint32_t)(cx0 - cm0), sp1 = (uint32_t)(cx1 - cm1);
        uint32_t csi0 = g_f5.c_step_idx[sp0 < 4096U ? sp0 : 4095U];
        uint32_t csi1 = g_f5.c_step_idx[sp1 < 4096U ? sp1 : 4095U];
        *(sraw_u32_ua *)(out + pos) = ((uint32_t)(((uint16_t)cm0 & 0xFFFU) | (csi0 << 12))) |
                                      ((uint32_t)(((uint16_t)cm1 & 0xFFFU) | (csi1 << 12)) << 16);
        const uint16x8_t v_8191 = vdupq_n_u16(8191U);
        auto quant_c16 = [&](int16x8_t d0, int16x8_t d1, int16_t cm, uint32_t csi) -> uint32_t {
            int16x8_t  v_cm = vdupq_n_s16(cm);
            uint16x8_t v_ch = vdupq_n_u16(g_f5.c_half[csi]);
            int16_t    r13  = g_f5.c_recip13[csi];
            int16x8_t  x0   = vreinterpretq_s16_u16(vshlq_n_u16(vminq_u16(vaddq_u16(vreinterpretq_u16_s16(vsubq_s16(d0, v_cm)), v_ch), v_8191), 2));
            int16x8_t  x1   = vreinterpretq_s16_u16(vshlq_n_u16(vminq_u16(vaddq_u16(vreinterpretq_u16_s16(vsubq_s16(d1, v_cm)), v_ch), v_8191), 2));
            uint8x8_t  q0   = vmovn_u16(vminq_u16(vreinterpretq_u16_s16(vqdmulhq_n_s16(x0, r13)), v_3));
            uint8x8_t  q1   = vmovn_u16(vminq_u16(vreinterpretq_u16_s16(vqdmulhq_n_s16(x1, r13)), v_3));
            uint32_t   lo   = swar_pack8x2(vget_lane_u64(vreinterpret_u64_u8(q0), 0));
            uint32_t   hi   = swar_pack8x2(vget_lane_u64(vreinterpret_u64_u8(q1), 0));
            return lo | (hi << 16);
        };
        *(sraw_u32_ua *)(out + pos + 4U) = quant_c16(dc0, dc1, cm0, csi0);
        *(sraw_u32_ua *)(out + pos + 8U) = quant_c16(dc2, dc3, cm1, csi1);
        pos += 12U;
    }

    out[0] = (uint8_t)((b_mode & 7U) | (((b_sub_sh >> 1) & 1U) << 3) | ((c_mode & 3U) << 4));
    return pos;
}

__attribute__((always_inline))
static inline uint32_t encode_rdc7_fast_half_neon(
    uint64_t w0,
    uint8x16_t xa0, uint8x16_t xb0, uint8x16_t xa1, uint8x16_t xb1,
    uint8x16_t v_vb_hi,
    uint8x16_t v_a0_idx, uint8x16_t v_a1_idx, int8x16_t v_a_sh, uint8x16_t v_a_mid,
    uint8x16_t v_bm, uint8x16_t v_one,
    int swap_ab,
    uint8_t *out)
{
    uint32_t b_step = (uint32_t)((w0 >> 59) & 0xFU);
    uint32_t b_b14  = (uint32_t)((w0 >> 45) & 0x3FFFU);
    uint32_t b_imin = (uint32_t)((w0 >> 40) & 31U);
    uint16_t b_sc   = (uint16_t)((2U + (b_step & 1U)) << (b_step >> 1));

    uint32_t a_step = (uint32_t)((w0 >> 28) & 0xFU);
    uint32_t a_b14  = (uint32_t)((w0 >> 14) & 0x3FFFU);
    uint32_t a_imin = (uint32_t)((w0 >> 9)  & 31U);
    uint16_t a_sc   = (uint16_t)((2U + (a_step & 1U)) << (a_step >> 1));

    uint8x16x2_t ba1 = { { xb1, xa1 } };
    uint8x16_t vb0 = vextq_u8(xb0, xb1, 3);
    uint8x16_t vb1 = vqtbl2q_u8(ba1, v_vb_hi);
    uint8x16_t b01 = vextq_u8(xa0, xa1, 2);

    uint32_t max_vb    = vmaxvq_u8(vmaxq_u8(vb0, vb1));
    uint32_t b_span_x2 = max_vb * (uint32_t)b_sc;
    uint32_t b_sub_sh  = (max_vb < 32U) ? 3U : ((max_vb < 64U) ? 2U : ((max_vb < 128U) ? 1U : 0U));

    int deep_sh = ((((b_b14 << 1) + b_span_x2) < 6800U) ? 1 : 0);

    if (__builtin_expect(b_span_x2 <= (deep_sh ? 6200U : 4200U) && a_step <= (deep_sh ? 10U : 9U) && a_step <= b_step + 4U, 1)) {
        uint8x16_t fa0 = vorrq_u8(vshrq_n_u8(vshlq_u8(vqtbl1q_u8(b01, v_a0_idx), v_a_sh), 1), v_a_mid);
        uint8x16_t fa1 = vorrq_u8(vshrq_n_u8(vshlq_u8(vqtbl1q_u8(xa1, v_a1_idx), v_a_sh), 1), v_a_mid);
        fa1 = vsetq_lane_u8(0U, fa1, 15);

        uint32_t sa0 = vaddvq_u16(vpaddlq_u8(fa0)), sa1 = vaddvq_u16(vpaddlq_u8(fa1));
        uint32_t sb0 = vaddvq_u16(vpaddlq_u8(vb0)), sb1 = vaddvq_u16(vpaddlq_u8(vb1));
        int32_t lr_dc_x16 = ((int32_t)sa0 - (int32_t)sa1) * (int32_t)a_sc -
                            ((int32_t)sb0 - (int32_t)sb1) * (int32_t)b_sc;
        int32_t lim_lr = (b_span_x2 > (deep_sh ? 3100U : 2100U)) ? (deep_sh ? 12000 : 6400) : (deep_sh ? 16000 : 8800);
        if (__builtin_expect(sraw_abs32(lr_dc_x16) <= lim_lr, 1)) {
            uint32_t sum_a  = sa0 + sa1;
            uint32_t sum_vb = sb0 + sb1;
            uint32_t b_mean_b14 = sraw_min_u32(16383U, b_b14 + ((((sum_vb + 16U) >> 5) * b_sc + 1U) >> 1));
            int32_t am_b12 = (int32_t)sraw_min_u32(4095U, (((a_b14 << 1) + (((sum_a + 16U) >> 5) * a_sc)) + 4U) >> 3);
            int is_b0 = (b_span_x2 <= (deep_sh ? 600U : 260U)) ? 1 : 0;
            int32_t gm_b12 = is_b0
                ? (int32_t)sraw_min_u32(4095U, (b_mean_b14 + 2U) >> 2)
                : (int32_t)sraw_min_u32(4095U, (((b_b14 << 1) + (((sum_vb + 16U) >> 5) * b_sc)) + 4U) >> 3);
            uint16_t mean_dc_u16 = (uint16_t)(int16_t)sraw_clamp_i32(am_b12 - gm_b12, -2048, 2047);

            uint32_t bh = (b_imin & 31U) | ((b_b14 & 0x3FFFU) << 5) | ((b_step & 0xFU) << 19) | ((b_sub_sh & 1U) << 23);
            if (__builtin_expect(b_span_x2 > (deep_sh ? 3100U : 2100U), 0)) {
                uint8_t mb2 = (uint8_t)(2U | (((b_sub_sh >> 1) & 1U) << 3));
                int8x16_t vsh2 = vdupq_n_s8((int8_t)b_sub_sh);
                out[0] = mb2;
                rdc7_write_u24_le(out + 1U, bh);
                *(sraw_u64_ua *)(out + 4U)  = rdc7_pack32x2(vshrq_n_u8(vshlq_u8(vb0, vsh2), 6), vshrq_n_u8(vshlq_u8(vb1, vsh2), 6));
                *(sraw_u16_ua *)(out + 12U) = mean_dc_u16;
                return 14U;
            }

            int8x16_t vsh_b = vdupq_n_s8((int8_t)b_sub_sh);
            uint8x16_t sh_vb0 = vshrq_n_u8(vshlq_u8(vb0, vsh_b), 7);
            uint8x16_t sh_vb1 = vshrq_n_u8(vshlq_u8(vb1, vsh_b), 7);
            uint32_t pk1 = rdc7_pack32x1_v(sh_vb0, sh_vb1, v_bm, v_one);
            uint8_t  mb1 = (uint8_t)(1U | (((b_sub_sh >> 1) & 1U) << 3));

            uint64_t w_lo_b0 = ((uint64_t)b_mean_b14 << 8) | ((uint64_t)mean_dc_u16 << 24);
            uint64_t w_lo_b1 = (uint64_t)mb1 | ((uint64_t)bh << 8) | ((uint64_t)pk1 << 32);
            *(sraw_u64_ua *)(out + 0U) = is_b0 ? w_lo_b0 : w_lo_b1;
            *(sraw_u16_ua *)(out + 8U) = mean_dc_u16;
            return is_b0 ? 5U : 10U;
        }
    }

    return encode_rdc7_slow_half_neon(b_step, b_b14, b_imin, b_sc, a_step, a_b14, a_imin, a_sc,
                                      vb0, vb1, b01, xa1, swap_ab, deep_sh, b_sub_sh, b_span_x2, out);
}

__attribute__((noinline))
static uint32_t fast_transcode_rdc7_row_neon(const uint8_t *src_row, uint8_t *dst_row, uint32_t cols_tile) {
    static const uint8_t kVbHiIdx[16] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 28, 29, 255 };
    static const uint8_t kA0Idx[16]   = { 0, 1, 2, 3, 4, 5, 6, 7,   7,  8,  9, 10, 11, 12, 13, 14 };
    static const uint8_t kA1Idx[16]   = { 0, 1, 2, 3, 4, 5, 6, 7,   7,  8,  9, 10, 11, 14, 15, 255 };
    static const int8_t  kAShift[16]  = { 7, 6, 5, 4, 3, 2, 1, 0,   7,  6,  5,  4,  3,  2,  1,  0 };
    static const uint8_t kAMid[16]    = { 32,16,8, 4, 2, 1, 0, 0,  32, 16,  8,  4,  2,  1,  0,  0 };
    static const uint8_t kBM[16]      = { 1,2,4,8,16,32,64,128, 1,2,4,8,16,32,64,128 };
    const uint8x16_t v_vb_hi   = vld1q_u8(kVbHiIdx);
    const uint8x16_t v_a0_idx  = vld1q_u8(kA0Idx);
    const uint8x16_t v_a1_idx  = vld1q_u8(kA1Idx);
    const int8x16_t  v_a_sh    = vld1q_s8(kAShift);
    const uint8x16_t v_a_mid   = vld1q_u8(kAMid);
    const uint8x16_t v_bm      = vld1q_u8(kBM);
    const uint8x16_t v_one     = vdupq_n_u8(1);

    uint32_t pos = 0U;
    for (uint32_t ct = 0; ct < cols_tile; ++ct) {
        const uint8_t *tile = src_row + (uint64_t)ct * 128ULL;
        uint32x4_t t0 = vld1q_u32((const uint32_t *)(tile + 0));
        uint32x4_t t1 = vld1q_u32((const uint32_t *)(tile + 16));
        uint32x4_t t2 = vld1q_u32((const uint32_t *)(tile + 32));
        uint32x4_t t3 = vld1q_u32((const uint32_t *)(tile + 48));
        uint32x4_t t4 = vld1q_u32((const uint32_t *)(tile + 64));
        uint32x4_t t5 = vld1q_u32((const uint32_t *)(tile + 80));
        uint32x4_t t6 = vld1q_u32((const uint32_t *)(tile + 96));
        uint32x4_t t7 = vld1q_u32((const uint32_t *)(tile + 112));

        uint64_t w_ev = vgetq_lane_u64(vreinterpretq_u64_u32(t0), 0);
        uint64_t w_od = vgetq_lane_u64(vreinterpretq_u64_u32(t0), 1);

        uint64x2_t ev01 = vuzp1q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t1));
        uint64x2_t od01 = vuzp2q_u64(vreinterpretq_u64_u32(t0), vreinterpretq_u64_u32(t1));
        uint64x2_t ev23 = vuzp1q_u64(vreinterpretq_u64_u32(t2), vreinterpretq_u64_u32(t3));
        uint64x2_t od23 = vuzp2q_u64(vreinterpretq_u64_u32(t2), vreinterpretq_u64_u32(t3));
        uint64x2_t ev45 = vuzp1q_u64(vreinterpretq_u64_u32(t4), vreinterpretq_u64_u32(t5));
        uint64x2_t od45 = vuzp2q_u64(vreinterpretq_u64_u32(t4), vreinterpretq_u64_u32(t5));
        uint64x2_t ev67 = vuzp1q_u64(vreinterpretq_u64_u32(t6), vreinterpretq_u64_u32(t7));
        uint64x2_t od67 = vuzp2q_u64(vreinterpretq_u64_u32(t6), vreinterpretq_u64_u32(t7));

        uint8x16_t ea0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(ev01), vreinterpretq_u32_u64(ev23))));
        uint8x16_t eb0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(ev01), vreinterpretq_u32_u64(ev23))));
        uint8x16_t oa0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(od01), vreinterpretq_u32_u64(od23))));
        uint8x16_t ob0 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(od01), vreinterpretq_u32_u64(od23))));
        uint8x16_t ea1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(ev45), vreinterpretq_u32_u64(ev67))));
        uint8x16_t eb1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(ev45), vreinterpretq_u32_u64(ev67))));
        uint8x16_t oa1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp1q_u32(vreinterpretq_u32_u64(od45), vreinterpretq_u32_u64(od67))));
        uint8x16_t ob1 = vrev32q_u8(vreinterpretq_u8_u32(vuzp2q_u32(vreinterpretq_u32_u64(od45), vreinterpretq_u32_u64(od67))));

        pos += encode_rdc7_fast_half_neon(w_ev, ea0, eb0, ea1, eb1, v_vb_hi, v_a0_idx, v_a1_idx, v_a_sh, v_a_mid, v_bm, v_one, 0, dst_row + pos);
        pos += encode_rdc7_fast_half_neon(w_od, oa0, ob0, oa1, ob1, v_vb_hi, v_a0_idx, v_a1_idx, v_a_sh, v_a_mid, v_bm, v_one, 1, dst_row + pos);
    }
    while (pos & 3U) dst_row[pos++] = 0U;
    return pos;
}

static void transcode_rdc6_strip_to_ring_neon(
    RecSession *ctx,
    uint32_t cols_tile,
    uint32_t rh_begin,
    uint32_t rh_end)
{
    if (rh_begin >= rh_end) return;
    if (ctx->raw_fmt == 7U) {
        const uint32_t src_row_bytes = cols_tile * 128U;
        const uint8_t *base_va       = ctx->lt_src_rdc6;
        uint8_t       *out_base      = ctx->lt_row_buf;
        const uint32_t row_stride    = ctx->lt_row_stride;
        for (uint32_t rh = rh_begin; rh < rh_end; ++rh) {
            const uint8_t *src_row = base_va + (uint64_t)rh * src_row_bytes;
            uint8_t       *dst_row = out_base + (uint64_t)rh * row_stride;
            ctx->lt_row_lens[rh] = fast_transcode_rdc7_row_neon(src_row, dst_row, cols_tile);
        }
        return;
    }
    alignas(16) uint8_t row_wrap[8192];
    const int use_rdc5 = (ctx->raw_fmt == 5U) ? 1 : 0;
    const uint32_t src_row_bytes = cols_tile * 128U;
    const uint32_t dst_row_bytes = cols_tile * (use_rdc5 ? 64U : 60U);
    if (dst_row_bytes > sizeof(row_wrap)) return;

    const uint64_t ring_bytes = ctx->ring_bytes;
    const uint8_t *base_va    = ctx->lt_src_rdc6;

    uint64_t row_pos = ctx->lt_ring_payload_pos + (uint64_t)rh_begin * dst_row_bytes;
    uint64_t roff    = row_pos % ring_bytes;

    for (uint32_t rh = rh_begin; rh < rh_end; ++rh) {
        const uint8_t *src_row = base_va + (uint64_t)rh * src_row_bytes;
        int      wraps   = ((roff + dst_row_bytes) > ring_bytes);
        uint8_t *dst_row = wraps ? row_wrap : (ctx->ring_mem + roff);

        if (use_rdc5) {
            fast_transcode_rdc5_row_neon(src_row, dst_row, cols_tile);
        } else {
            fast_transcode_row_neon(src_row, dst_row, cols_tile);
        }

        if (wraps) {
            ring_write_at(ctx, row_pos, row_wrap, dst_row_bytes);
        }
        row_pos += dst_row_bytes;
        roff    += dst_row_bytes;
        if (roff >= ring_bytes) roff -= ring_bytes;
    }
}
#endif

#if defined(__aarch64__)
static uint32_t lt_consume_work_rows(RecSession *ctx, uint32_t want_seq) {
    uint32_t done_here = 0U;
    const uint32_t rows_total = ctx->lt_rows_half;
    const uint32_t cols_tile  = ctx->lt_cols_tile;
    for (;;) {
        uint64_t cur = ctx->lt_work_cursor;
        if ((uint32_t)(cur >> 32) != want_seq) break;
        uint32_t r0 = (uint32_t)cur;
        if (r0 >= rows_total) break;
        uint32_t chunk = (rows_total - r0 > 16U) ? 16U : (rows_total - r0);
        uint64_t nxt = ((uint64_t)want_seq << 32) | (uint64_t)(r0 + chunk);
        if (__sync_val_compare_and_swap(&ctx->lt_work_cursor, cur, nxt) == cur) {
            transcode_rdc6_strip_to_ring_neon(ctx, cols_tile, r0, r0 + chunk);
            __sync_add_and_fetch(&ctx->lt_rows_done, chunk);
            done_here += chunk;
        }
    }
    return done_here;
}
#endif

// Move calling thread into root /dev/cgroup/tasks (unrestricted cpuset.cpus = 0-3, empty cpus_migratable)
// so all 4 Cortex-A35 cores (including idle CPU 3!) can crunch SRAW LT tiles concurrently
static uint32_t unlock_thread_cpus(uint64_t preferred_mask) {
    long tid = g_host.sc4(178 /* SYS_gettid */, 0, 0, 0, 0);
    if (tid > 0) {
        char tbuf[24];
        StrBuf sb;
        sb_init(sb, tbuf, sizeof(tbuf));
        sb_u64(sb, (uint64_t)tid);
        sb_ch(sb, '\n');
        long cfd = g_host.sc4(56 /* openat */, -100, (long)"/dev/cgroup/tasks", 1 /* O_WRONLY */, 0);
        if (cfd >= 0) {
            g_host.sc4(64 /* write */, cfd, (long)sb.buf, (long)sb.len, 0);
            g_host.sc4(57 /* close */, cfd, 0, 0, 0);
        }
    }
    uint64_t mask = preferred_mask;
    if (g_host.sc4(122 /* SYS_sched_setaffinity */, 0, 8, (long)&mask, 0) < 0 && preferred_mask != 0xFULL) {
        mask = 0xFULL;
        g_host.sc4(122 /* SYS_sched_setaffinity */, 0, 8, (long)&mask, 0);
    }
    uint64_t got = 0ULL;
    g_host.sc4(123 /* SYS_sched_getaffinity */, 0, 8, (long)&got, 0);
    return (uint32_t)(got & 0xFFULL);
}

static void *sraw_lt_worker(void *arg) {
    LtWorkerArg *wa = (LtWorkerArg *)arg;
    RecSession *ctx = wa->ctx;
    uint32_t widx   = wa->worker_idx;
    uint32_t seen_seq = 0U;

    uint32_t aff = unlock_thread_cpus((widx == 2U) ? 0x8ULL : 0xFULL);
    if (widx == 2U) ctx->lt_w2_aff = aff;

    while (!ctx->lt_workers_stop) {
        uint32_t cur_seq = ctx->lt_job_seq;
        if (cur_seq == seen_seq) {
            struct { long tv_sec; long tv_nsec; } tmo = { 0L, 20000000L };
            g_host.sc6(98 /* SYS_futex */, (long)&ctx->lt_job_seq, 128 /* FUTEX_WAIT_PRIVATE */, (long)seen_seq, (long)&tmo, 0, 0);
            continue;
        }
        __sync_synchronize();
        seen_seq = cur_seq;
        if (ctx->lt_workers_stop) break;
#if defined(__aarch64__)
        lt_consume_work_rows(ctx, cur_seq);
#endif
    }

    __sync_synchronize();
    ctx->lt_worker_exited[widx] = 1;
    return 0;
}

static inline void ring_append(RecSession *ctx, const void *src, uint64_t len) {
    const uint8_t *s = (const uint8_t *)src;
    uint64_t wp = ctx->write_pos;
    while (len > 0ULL) {
        uint64_t off = wp % ctx->ring_bytes;
        uint64_t chunk = ctx->ring_bytes - off;
        if (chunk > len) chunk = len;
        sraw_copy(ctx->ring_mem + off, s, chunk);
        s += chunk;
        wp += chunk;
        len -= chunk;
    }
    __sync_synchronize();
    ctx->write_pos = wp;
}

static inline void ring_pad_zeros(RecSession *ctx, uint64_t pad_len) {
    static const uint8_t kZeroPage[4096] = {0};
    while (pad_len > 0ULL) {
        uint64_t c = (pad_len > 4096ULL) ? 4096ULL : pad_len;
        ring_append(ctx, kZeroPage, c);
        pad_len -= c;
    }
}

// ADT OSAL helper for 48 kHz stereo audio capture
static int adt_send_df_msg(uint32_t src_mbx, uint32_t reply_mbx, uint8_t *adt_msg, uint16_t msg_len) {
    if (!g_df.ok) return -1;
    alignas(16) uint8_t df_msg[512];
    alignas(16) uint8_t df_sender[64];
    sraw_zero(df_msg, sizeof(df_msg));
    sraw_zero(df_sender, sizeof(df_sender));
    g_df.msg_ctor(df_msg);
    g_df.sender_ctor(df_sender);
    int rc = g_df.msg_set_data(df_msg, adt_msg, msg_len);
    if (rc == 0) {
        g_df.msg_set_src(df_msg, src_mbx);
        g_df.msg_set_reply(df_msg, reply_mbx);
        rc = g_df.sender_send_async(df_sender, 0x827F0741U /* ADT_DST_OSAL_ID */, df_msg);
    }
    g_df.sender_dtor(df_sender);
    g_df.msg_dtor(df_msg);
    return rc;
}

static int adt_free_dmm_unit(uint32_t free_mbx, uint32_t unit_handle) {
    void *msg = 0;
    if (g_host.osal_valloc(0x0061003CU, &msg, 40U, 1U) != 0 || !msg) return -1;
    sraw_zero(msg, 40U);
    ((uint8_t *)msg)[0] = 0x23U; // DMM_FREE_UNIT
    put_u32_le((uint8_t *)msg + 8U, unit_handle);
    g_host.osal_set_src(msg, free_mbx);
    if (g_host.osal_snd(0x0061003CU, msg) != 0) {
        g_host.osal_free(0x0061003CU, msg);
        return -2;
    }
    uint64_t deadline = now_ns() + 400000000ULL;
    while (now_ns() < deadline) {
        void *rsp = 0;
        if (g_host.osal_rcv_tmo(free_mbx, &rsp, 0U) == 0 && rsp) {
            g_host.osal_free(free_mbx, rsp);
            return 0;
        }
        sleep_us(1000U);
    }
    return -3;
}

static const uint8_t *adt_unwrap(const void *raw_msg) {
    const uint8_t *m = (const uint8_t *)raw_msg;
    if (get_u32_le(m + 4U) == 0xA0A0A0A0U) {
        uint32_t off = get_u32_le(m + 12U);
        if (off < 512U) return m + off;
    }
    return m;
}

static void adt_copy_phys(long mem_fd, uint64_t phys, uint32_t len,
                          uint8_t *ring, uint32_t cap,
                          volatile uint64_t *io_wpos, volatile uint64_t *rpos_ptr) {
    if (!phys || !len || len > 1048576U || mem_fd < 0 || !ring || cap == 0U) return;
    if (phys < 0x01000000ULL || phys > 0x0600000000ULL) return;
    uint64_t off = phys & ~0xfffULL;
    uint64_t pad = phys - off;
    uint64_t mlen = (pad + (uint64_t)len + 0xfffULL) & ~0xfffULL;
    long mr = g_host.sc6(222, 0, (long)mlen, 1 /* PROT_READ */, 1 /* MAP_SHARED */, mem_fd, (long)off);
    if (mr <= 0 || (uint64_t)mr >= 0xfffffffffffff000ULL) return;
    uint64_t wpos = *io_wpos;
    uint64_t rpos = *rpos_ptr;
    uint64_t used = (wpos >= rpos) ? (wpos - rpos) : 0ULL;
    if (used + (uint64_t)len <= (uint64_t)cap) {
        const uint8_t *src = (const uint8_t *)mr + pad;
        uint64_t rem = len;
        uint64_t cur = wpos;
        while (rem > 0ULL) {
            uint64_t roff = cur % (uint64_t)cap;
            uint64_t c = (uint64_t)cap - roff;
            if (c > rem) c = rem;
            sraw_copy(ring + roff, src, c);
            src += c;
            cur += c;
            rem -= c;
        }
        __sync_synchronize();
        *io_wpos = wpos + (uint64_t)len;
    }
    g_host.sc4(215, mr, (long)mlen, 0, 0);
}

// Stream newly captured 48 kHz Stereo PCM samples directly into the single sequential .SRAW 4 MiB VPG ring
// as an AUD3 packet (zero second-file seeks on SD card, power-loss recoverable, unlimited take length!)
static void flush_pending_audio_to_sraw_ring(RecSession *ctx) {
    if (!ctx || !ctx->aud_buf || !ctx->aud_idx_entries || ctx->aud_cap == 0U) return;
    while (ctx->aud_idx_count < kSrawMaxIndexFrames) {
        uint64_t aw = ctx->aud_write_pos;
        __sync_synchronize();
        uint64_t ar = ctx->aud_stream_pos;
        uint64_t avail = (aw > ar) ? ((aw - ar) & ~3ULL) : 0ULL;
        if (avail == 0ULL) break;
        if (avail > 262144ULL) avail = 262144ULL; // max 256 KiB per packet
        uint32_t pcm_len = (uint32_t)avail;
        uint32_t pad_len = (16U - (pcm_len & 15U)) & 15U;
        uint64_t pkt_bytes = (uint64_t)kSrawFrameHdrBytes + (uint64_t)pcm_len + (uint64_t)pad_len;
        uint64_t used_ring = ctx->write_pos - ctx->disk_pos;
        if (used_ring + pkt_bytes + (4ULL * 1024ULL * 1024ULL) > ctx->ring_bytes) {
            break;
        }

        uint64_t chunk_off = ctx->write_pos;
        uint8_t ahdr[kSrawFrameHdrBytes];
        sraw_zero(ahdr, sizeof(ahdr));
        put_u32_le(ahdr + 0,  kSrawAudioMagic); // "AUD3"
        put_u32_le(ahdr + 4,  ctx->aud_idx_count);
        put_u32_le(ahdr + 8,  pcm_len);
        put_u16_le(ahdr + 12, (uint16_t)pad_len);
        put_u64_le(ahdr + 16, now_ns());
        put_u64_le(ahdr + 24, ar / 4ULL); // cumulative stereo sample offset
        ring_append(ctx, ahdr, kSrawFrameHdrBytes);

        uint64_t rem = pcm_len;
        uint64_t cur = ar;
        while (rem > 0ULL) {
            uint64_t roff = cur % (uint64_t)ctx->aud_cap;
            uint64_t c = (uint64_t)ctx->aud_cap - roff;
            if (c > rem) c = rem;
            ring_append(ctx, ctx->aud_buf + roff, c);
            cur += c;
            rem -= c;
        }
        if (pad_len > 0U) {
            ring_pad_zeros(ctx, pad_len);
        }

        uint8_t *ae = ctx->aud_idx_entries + (uint64_t)ctx->aud_idx_count * kSrawIndxEntryBytes;
        put_u64_le(ae + 0,  chunk_off + kSrawFrameHdrBytes);
        put_u32_le(ae + 8,  pcm_len);
        put_u32_le(ae + 12, ctx->aud_idx_count);
        ++ctx->aud_idx_count;

        __sync_synchronize();
        ctx->aud_stream_pos = ar + (uint64_t)pcm_len;
    }
}

static void *sraw_audio_thread(void *arg) {
    RecSession *ctx = (RecSession *)arg;
    ensure_apis_resolved();
    if (!g_df.ok || !ctx->aud_buf) {
        ctx->audio_finished = 1;
        return 0;
    }

    uint32_t recv_mbx = 0U, free_mbx = 0U;
    if (g_host.osal_dyn_id(42U, 0x2D9U, (uint64_t)&recv_mbx) != 0 ||
        g_host.osal_dyn_id(42U, 0x2D9U, (uint64_t)&free_mbx) != 0 ||
        !recv_mbx || !free_mbx) {
        if (recv_mbx) g_host.osal_dyn_id(74U, 0U, recv_mbx);
        if (free_mbx) g_host.osal_dyn_id(74U, 0U, free_mbx);
        ctx->audio_finished = 1;
        return 0;
    }

    long mem_fd = g_host.sc4(56, -100, (long)"/dev/mem", 0x101000 /* O_RDONLY|O_SYNC */, 0);
    if (mem_fd < 0) {
        g_host.osal_dyn_id(74U, 0U, recv_mbx);
        g_host.osal_dyn_id(74U, 0U, free_mbx);
        ctx->audio_finished = 1;
        return 0;
    }

    // Phase 1: SET_OUTPUT_FORMAT_PARAM (0x200c / 0x1000)
    uint8_t msg[32];
    sraw_zero(msg, sizeof(msg));
    msg[0] = 0x0CU; msg[1] = 0x20U;
    msg[2] = 0x00U; msg[3] = 0x10U;
    msg[4] = 0x14U; msg[5] = 0x00U;
    msg[6] = 0x01U; msg[7] = 0x00U;
    put_u32_le(msg + 8U, recv_mbx);
    put_u32_le(msg + 12U, 0U);
    msg[16] = 0x10U;
    int setup_ok = 0;
    if (adt_send_df_msg(recv_mbx, recv_mbx, msg, 20U) == 0) {
        uint64_t dl = now_ns() + 600000000ULL;
        while (now_ns() < dl) {
            void *raw = 0;
            if (g_host.osal_rcv_tmo(recv_mbx, &raw, 0U) == 0 && raw) {
                const uint8_t *p = adt_unwrap(raw);
                uint16_t cmd = (uint16_t)(p[2] | ((uint16_t)p[3] << 8));
                if (cmd == 0x2000U) {
                    setup_ok = (get_u32_le(p + 8U) == 0U) ? 1 : 0;
                    g_host.osal_free(recv_mbx, raw);
                    break;
                } else if (cmd == 0x3000U) {
                    adt_free_dmm_unit(free_mbx, get_u32_le(p + 12U));
                }
                g_host.osal_free(recv_mbx, raw);
            } else {
                sleep_us(2000U);
            }
        }
    }

    // Phase 2: UVC_STREAMING_MODE (0x200c / 0x1001, enable=1)
    int started = 0;
    int start_ack = 0;
    if (setup_ok && !ctx->audio_stop) {
        sraw_zero(msg, sizeof(msg));
        msg[0] = 0x0CU; msg[1] = 0x20U;
        msg[2] = 0x01U; msg[3] = 0x10U;
        msg[4] = 0x10U; msg[5] = 0x00U;
        msg[6] = 0x01U; msg[7] = 0x00U;
        msg[8] = 1U;
        if (adt_send_df_msg(recv_mbx, recv_mbx, msg, 16U) == 0) {
            started = 1;
        }
    }

    while (started && !ctx->audio_stop) {
        void *raw = 0;
        if (g_host.osal_rcv_tmo(recv_mbx, &raw, 0U) == 0 && raw) {
            const uint8_t *p = adt_unwrap(raw);
            uint16_t cmd = (uint16_t)(p[2] | ((uint16_t)p[3] << 8));
            if (cmd == 0x2001U) {
                start_ack = 1;
            } else if (cmd == 0x3000U) {
                uint64_t pkt_ns = now_ns();
                uint32_t uhandle = get_u32_le(p + 12U);
                uint64_t phys1   = get_u64_le(p + 32U);
                uint32_t sz1     = get_u32_le(p + 40U);
                uint64_t phys2   = get_u64_le(p + 48U);
                uint32_t sz2     = get_u32_le(p + 56U);
                uint32_t pkt_bytes = sz1 + sz2;
                if (ctx->first_audio_ns == 0ULL && pkt_bytes > 0U) {
                    // Packet arrives at end of its ~32 ms window (192000 B/s -> 5208.33 ns/byte)
                    uint64_t dur_ns = ((uint64_t)pkt_bytes * 1000000ULL) / 192ULL;
                    ctx->first_audio_ns = (pkt_ns > dur_ns) ? (pkt_ns - dur_ns) : pkt_ns;
                }
                if (sz1 > 0U) adt_copy_phys(mem_fd, phys1, sz1, ctx->aud_buf, ctx->aud_cap, &ctx->aud_write_pos, &ctx->aud_stream_pos);
                if (sz2 > 0U) adt_copy_phys(mem_fd, phys2, sz2, ctx->aud_buf, ctx->aud_cap, &ctx->aud_write_pos, &ctx->aud_stream_pos);
                adt_free_dmm_unit(free_mbx, uhandle);
                ctx->audio_ok = 1;
                g_audio_live = 1U;
            }
            g_host.osal_free(recv_mbx, raw);
        } else {
            sleep_us(2000U);
        }
    }

    // Phase 3: Disable ADT streaming and drain trailing 0x3000 DMM units
    if (started) {
        sraw_zero(msg, sizeof(msg));
        msg[0] = 0x0CU; msg[1] = 0x20U;
        msg[2] = 0x01U; msg[3] = 0x10U;
        msg[4] = 0x10U; msg[5] = 0x00U;
        msg[6] = 0x01U; msg[7] = 0x00U;
        msg[8] = 0U;
        adt_send_df_msg(recv_mbx, recv_mbx, msg, 16U);
        int need_acks = start_ack ? 1 : 2;
        uint64_t dl = now_ns() + 500000000ULL;
        while (now_ns() < dl && need_acks > 0) {
            void *raw = 0;
            if (g_host.osal_rcv_tmo(recv_mbx, &raw, 0U) == 0 && raw) {
                const uint8_t *p = adt_unwrap(raw);
                uint16_t cmd = (uint16_t)(p[2] | ((uint16_t)p[3] << 8));
                if (cmd == 0x2001U) --need_acks;
                else if (cmd == 0x3000U) adt_free_dmm_unit(free_mbx, get_u32_le(p + 12U));
                g_host.osal_free(recv_mbx, raw);
            } else {
                sleep_us(2000U);
            }
        }
        // Final non-blocking drain
        for (int i = 0; i < 16; ++i) {
            void *raw = 0;
            if (g_host.osal_rcv_tmo(recv_mbx, &raw, 0U) != 0 || !raw) break;
            const uint8_t *p = adt_unwrap(raw);
            uint16_t cmd = (uint16_t)(p[2] | ((uint16_t)p[3] << 8));
            if (cmd == 0x3000U) adt_free_dmm_unit(free_mbx, get_u32_le(p + 12U));
            g_host.osal_free(recv_mbx, raw);
        }
    }

    g_host.sc4(57, mem_fd, 0, 0, 0);
    g_host.osal_dyn_id(74U, 0U, recv_mbx);
    g_host.osal_dyn_id(74U, 0U, free_mbx);
    __sync_synchronize();
    ctx->audio_finished = 1;
    return 0;
}

// Background 4 MiB streaming writer thread
static volatile int g_writer_finished = 0;

static void *sraw_writer_thread(void *arg) {
    RecSession *ctx = (RecSession *)arg;
    uint64_t t_rate0 = now_ns();
    uint64_t bytes_rate0 = 0ULL;
    const uint64_t kPrefaultStep = 8ULL * 1024ULL * 1024ULL;

    for (;;) {
        uint64_t pf = ctx->ring_prefaulted;
        if (pf < ctx->ring_bytes) {
            uint64_t chunk = ((ctx->ring_bytes - pf) > kPrefaultStep) ? kPrefaultStep : (ctx->ring_bytes - pf);
            prefault_anon_pages(ctx->ring_mem + pf, chunk);
            __sync_synchronize();
            ctx->ring_prefaulted = pf + chunk;
        }

        uint64_t wp = ctx->write_pos;
        uint64_t dp = ctx->disk_pos;
        uint64_t avail = (wp >= dp) ? (wp - dp) : 0ULL;

        if (avail >= kAlignedIoChunk) {
            uint64_t off = dp % ctx->ring_bytes;
            // ring_bytes is an exact multiple of kAlignedIoChunk (4 MiB), so off + 4 MiB never wraps mid-chunk!
            int wr = g_fsys.write_fn(ctx->sraw_fd, ctx->ring_mem + off, kAlignedIoChunk);
            if (wr != (int)kAlignedIoChunk) {
                ctx->writer_err = -10;
                break;
            }
            dp += kAlignedIoChunk;
            __sync_synchronize();
            ctx->disk_pos = dp;

            uint64_t tn = now_ns();
            if (tn > t_rate0 + 250000000ULL) {
                uint64_t db = dp - bytes_rate0;
                uint64_t dt_us = (tn - t_rate0) / 1000ULL;
                if (dt_us > 0ULL) {
                    // MB/s * 10 = (bytes * 10) / dt_us (decimal MB/s) or MiB/s * 10
                    g_live_mbs_x10 = (uint32_t)((db * 10ULL) / (dt_us * 1048576ULL / 1000000ULL + 1ULL));
                }
                t_rate0 = tn;
                bytes_rate0 = dp;
            }
            continue;
        }

        if (ctx->capture_done) {
            // Leave final < 4 MiB tail in ring_mem so sraw_session_thread writes it AFTER Fsys_PGExit!
            // That guarantees 100% of writes during Fsys_PGEnter are exact 4 MiB aligned chunks.
            break;
        }
        sleep_us(1500U);
    }

    __sync_synchronize();
    g_writer_finished = 1;
    return 0;
}

static void update_hud_text(void) {
    uint32_t st = g_rec_state;
    uint32_t md = g_rec_mode;
    if (st == 0U && md == 0U) {
        g_hud_line[0] = 0;
        g_hud_blink = 1U;
        return;
    }
    StrBuf sb;
    sb_init(sb, g_hud_line, sizeof(g_hud_line));
    if (st == 2U) {
        uint64_t elapsed_ns = 0ULL;
        uint64_t t0 = g_rec_start_ns;
        if (t0 > 0ULL) {
            uint64_t tn = now_ns();
            if (tn > t0) elapsed_ns = tn - t0;
        }
        uint64_t elapsed_s = elapsed_ns / 1000000000ULL;
        g_hud_blink = (((elapsed_ns / 500000000ULL) & 1ULL) == 0ULL) ? 1U : 0U;

        sb_str(sb, is_lt_raw_fmt(g_active_raw_fmt) ? "REC LT 4.2K " : "REC HQ 4.2K ");
        sb_u32_pad(sb, (uint32_t)(elapsed_s / 60ULL), 2);
        sb_ch(sb, ':');
        sb_u32_pad(sb, (uint32_t)(elapsed_s % 60ULL), 2);
        sb_ch(sb, ' ');
        sb_u64(sb, g_live_mbs_x10 / 10U);
        sb_str(sb, "MB/S ");
        sb_str(sb, g_simultaneous_mp4 ? "+MP4 " : (g_audio_live ? "48K " : "--- "));
        if (g_ring_drops == 0U) {
            sb_str(sb, "0-DRP");
        } else {
            sb_str(sb, "DRP:");
            sb_u64(sb, g_ring_drops);
        }
    } else if (st == 1U) {
        g_hud_blink = 1U;
        sb_str(sb, "ARMING 12-BIT SRAW...");
    } else if (st == 3U) {
        g_hud_blink = 1U;
        sb_str(sb, "SAVING SRAW + 48K AUDIO...");
    } else {
        g_hud_blink = 1U;
        sb_str(sb, "SRAW 12B STBY [");
        if (md == 1U) {
            sb_str(sb, "LT");
        } else if (md == 2U) {
            sb_str(sb, "HQ");
        } else {
            int sd = 1, sl = 1;
            char dr = choose_recording_drive(3U, &sd, &sl);
            if (dr) sb_str(sb, sd ? "AUTO:LT" : "AUTO:HQ");
            else sb_str(sb, "AUTO");
        }
        sb_ch(sb, ']');
    }
}

// Main capture session worker thread (spawned per recording take)
static void *sraw_session_thread(void *) {
    if (g_host.ensure_osal_init) g_host.ensure_osal_init();
    int sim_mp4        = (g_simultaneous_mp4 != 0U) ? 1 : 0;
    g_frames_written   = 0U;
    g_ring_drops       = 0U;
    g_tear_drops       = 0U;
    g_live_mbs_x10     = 0U;
    g_audio_live       = sim_mp4 ? 1U : 0U;
    g_rec_start_ns     = 0ULL;
    init_rdc5_fast_luts();
    update_hud_text();

    int og_active = 1;
    if (g_host.appfw_base) {
        og_active = (*(volatile uint32_t *)(g_host.appfw_base + 0x7f83490) == 0U) ? 1 : 0;
    }

    int is_sd = 0, slot_1based = 1;
    uint32_t mode_snap = g_rec_mode;
    char drive = 0;
    if (sim_mp4 && g_mpr_target_sraw_path[0]) {
        drive = (char)g_mpr_mp4_drive;
        is_sd = is_drive_sd_card(drive, &slot_1based);
        if (g_mpr_mp4_is_sd) is_sd = 1;
    } else {
        drive = choose_recording_drive(mode_snap, &is_sd, &slot_1based);
    }
    if (!drive) {
        log_rec_err("NO_DRIVE", -1, (g_fsys.ok && g_fsys.get_drives) ? g_fsys.get_drives() : 0ULL);
        g_host.show_toast("SRAW ERR: NO CARD MOUNTED", 2000U);
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }
    g_active_drive = drive;

    // Select codec format: 1 = SRAW LT (RDC7 v3, VBR ~28 B/tile), 2 = SRAW HQ (RDC6, 128 B/tile), 3 = Auto (CFexpress->HQ, SD->LT)
    uint32_t want_raw_fmt = 6U;
    if (mode_snap == 1U) want_raw_fmt = 7U;
    else if (mode_snap == 2U) want_raw_fmt = 6U;
    else want_raw_fmt = is_sd ? 7U : 6U;
    if (g_force_raw_fmt_override == 4U || g_force_raw_fmt_override == 5U ||
        g_force_raw_fmt_override == 6U || g_force_raw_fmt_override == 7U) {
        want_raw_fmt = g_force_raw_fmt_override;
    }
    g_active_raw_fmt = want_raw_fmt;

    uint32_t min_dmm_needed = kDmmSlot0Offset + kDmmSlotCap;

    uint64_t dmm_pa = 0;
    uint8_t *dmm_va = 0;
    uint32_t dmm_sz = 0;
    int dmm_rc = shared_dmm_acquire(&dmm_pa, &dmm_va, &dmm_sz);
    if (dmm_rc != 0 || dmm_sz < min_dmm_needed) {
        log_rec_err("DMM_BUSY", dmm_rc, dmm_sz);
        if (dmm_va) shared_dmm_release();
        g_host.show_toast("SRAW ERR: DMM POOL BUSY", 2000U);
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }

    long dma_fd = g_host.sc4(56, -100, (long)"/dev/pcidma", 2, 0);
    RingProbeInfo rinfo;
    int prc = probe_cp_ring_slots(dma_fd, dmm_pa + kDmmProbeOffset, dmm_va + kDmmProbeOffset, og_active, &rinfo);
    if (prc != 0 || !rinfo.ok || rinfo.frame_bytes == 0U || rinfo.frame_bytes > kDmmSlotCap) {
        log_rec_err("RING_PROBE", prc, rinfo.frame_bytes);
        if (dma_fd >= 0) g_host.sc4(57, dma_fd, 0, 0, 0);
        shared_dmm_release();
        g_host.show_toast("SRAW ERR: ENTER MOVIE LIVE VIEW", 2200U);
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }

    uint32_t cols_tile_init = rinfo.width / 64U;
    uint32_t rows_half_init = rinfo.height / 2U;
    uint32_t lt_tile_bytes  = (want_raw_fmt == 7U) ? 30U : ((want_raw_fmt == 5U) ? 64U : 60U);
    uint32_t lt_frame_bytes = cols_tile_init * rows_half_init * lt_tile_bytes;
    if (is_lt_raw_fmt(want_raw_fmt) &&
        (lt_frame_bytes == 0U || cols_tile_init > 128U || (want_raw_fmt == 7U && rows_half_init > 1536U))) {
        want_raw_fmt = 6U;
        g_active_raw_fmt = 6U;
    }

    int dual_ap_dmm = (dmm_sz >= (kDmmSlot1Offset + kDmmSlotCap));

    // Allocate RecSession + 68/56/44 MiB ring + 1 MiB index (+ 8 MiB audio ring ONLY in standalone mode!)
    long sess_mr = g_host.sc6(222, 0, (long)((sizeof(RecSession) + 4095ULL) & ~4095ULL), 3, 0x22 /* MAP_PRIVATE|MAP_ANON */, -1, 0);
    if (sess_mr <= 0 || (uint64_t)sess_mr >= 0xfffffffffffff000ULL) {
        g_host.sc4(57, dma_fd, 0, 0, 0);
        shared_dmm_release();
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }
    RecSession *ctx = (RecSession *)sess_mr;
    sraw_zero(ctx, sizeof(*ctx));
    ctx->drive            = drive;
    ctx->is_sd            = is_sd;
    ctx->slot_1based      = slot_1based;
    ctx->simultaneous_mp4 = sim_mp4;
    ctx->mode_key         = og_active ? 0x0821U : 0x0820U;
    ctx->raw_fmt          = want_raw_fmt;
    ctx->width            = rinfo.width;
    ctx->height           = rinfo.height;
    ctx->active_w         = rinfo.active_w;
    ctx->active_h         = rinfo.active_h;
    ctx->rdc6_frame_bytes = rinfo.frame_bytes;
    ctx->frame_bytes      = is_lt_raw_fmt(want_raw_fmt) ? lt_frame_bytes : rinfo.frame_bytes;
    ctx->max_frame_bytes  = ctx->frame_bytes;
    ctx->fps_num          = 25U;
    ctx->fps_den          = 1U;
    ctx->have_hw_fps      = query_live_camera_fps(&ctx->fps_num, &ctx->fps_den, &ctx->is_sq_mode);
    g_active_w            = rinfo.active_w;
    g_active_h            = rinfo.active_h;

    long lt_row_mr = -1;
    if (ctx->raw_fmt == 7U) {
        uint32_t rdc7_hdr_bytes = (16U + (rows_half_init + 1U) * 4U + 15U) & ~15U;
        ctx->lt_row_stride      = ((cols_tile_init * 68U) + 63U) & ~63U;
        ctx->lt_row_buf_bytes   = ((uint64_t)rows_half_init * (uint64_t)ctx->lt_row_stride + 4095ULL) & ~4095ULL;
        ctx->max_frame_bytes    = rdc7_hdr_bytes + rows_half_init * ctx->lt_row_stride + 16U;
        if (!dual_ap_dmm && (uint64_t)kDmmLtOutOffset + ctx->lt_row_buf_bytes <= (uint64_t)dmm_sz) {
            ctx->lt_row_buf = dmm_va + kDmmLtOutOffset;
        } else {
            lt_row_mr = g_host.sc6(222, 0, (long)ctx->lt_row_buf_bytes, 3, 0x22, -1, 0);
            if (lt_row_mr > 0 && (uint64_t)lt_row_mr < 0xfffffffffffff000ULL) {
                ctx->lt_row_buf = (uint8_t *)lt_row_mr;
            }
        }
    }

    // OOM-safe RAM sizing for A7S III MP Linux (MemFree ~78 MiB, MemAvailable ~114 MiB):
    // In simultaneous MP4+SRAW mode, libmpr.so records 48 kHz LPCM stereo audio directly into companion Cxxxx.MP4,
    // saving 9 MiB of Linux RAM (8 MiB aud_buf + 1 MiB aud_idx_entries)!
    const uint32_t try_mibs[5] = { 68U, 56U, 44U, 32U, 24U };
    uint64_t ring_sz = 0ULL;
    long ring_mr = -1;
    for (int ri = 0; ri < 5; ++ri) {
        uint64_t try_sz = (uint64_t)try_mibs[ri] * 1024ULL * 1024ULL;
        long mr = g_host.sc6(222, 0, (long)try_sz, 3, 0x22, -1, 0);
        if (mr > 0 && (uint64_t)mr < 0xfffffffffffff000ULL) {
            ring_sz = try_sz;
            ring_mr = mr;
            break;
        }
    }
    long idx_mr  = g_host.sc6(222, 0, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 3, 0x22, -1, 0);
    long aidx_mr = sim_mp4 ? -1 : g_host.sc6(222, 0, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 3, 0x22, -1, 0);
    uint32_t aud_cap = sim_mp4 ? 0U : (8U * 1024U * 1024U);
    long aud_mr  = sim_mp4 ? -1 : g_host.sc6(222, 0, (long)aud_cap, 3, 0x22, -1, 0);

    if (ring_mr <= 0 || (uint64_t)ring_mr >= 0xfffffffffffff000ULL ||
        idx_mr <= 0 || (uint64_t)idx_mr >= 0xfffffffffffff000ULL ||
        (ctx->raw_fmt == 7U && !ctx->lt_row_buf)) {
        log_rec_err("OUT_OF_RAM", -12, ring_sz);
        if (lt_row_mr > 0 && (uint64_t)lt_row_mr < 0xfffffffffffff000ULL) g_host.sc4(215, lt_row_mr, (long)ctx->lt_row_buf_bytes, 0, 0);
        if (ring_mr > 0 && (uint64_t)ring_mr < 0xfffffffffffff000ULL) g_host.sc4(215, ring_mr, (long)ring_sz, 0, 0);
        if (idx_mr > 0 && (uint64_t)idx_mr < 0xfffffffffffff000ULL) g_host.sc4(215, idx_mr, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        if (aidx_mr > 0 && (uint64_t)aidx_mr < 0xfffffffffffff000ULL) g_host.sc4(215, aidx_mr, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        if (aud_mr > 0 && (uint64_t)aud_mr < 0xfffffffffffff000ULL) g_host.sc4(215, aud_mr, (long)aud_cap, 0, 0);
        g_host.sc4(215, sess_mr, (long)((sizeof(RecSession) + 4095ULL) & ~4095ULL), 0, 0);
        g_host.sc4(57, dma_fd, 0, 0, 0);
        shared_dmm_release();
        g_host.show_toast("SRAW ERR: OUT OF RAM", 2000U);
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }

    ctx->ring_mem    = (uint8_t *)ring_mr;
    ctx->ring_bytes  = ring_sz;
    ctx->idx_entries = (uint8_t *)idx_mr;
    if (aidx_mr > 0 && (uint64_t)aidx_mr < 0xfffffffffffff000ULL) {
        ctx->aud_idx_entries = (uint8_t *)aidx_mr;
    }
    if (aud_mr > 0 && (uint64_t)aud_mr < 0xfffffffffffff000ULL) {
        ctx->aud_buf = (uint8_t *)aud_mr;
        ctx->aud_cap = aud_cap;
    }

    // Pre-fault only the initial 8 MiB of ring_mem during ARMING (< 20 ms latency so Frame 0 starts in lockstep
    // with simultaneous Cxxxx.MP4!) while sraw_writer_thread progressively pre-faults the remaining 60 MiB ahead!
    const uint64_t kInitialRingPrefault = 8ULL * 1024ULL * 1024ULL;
    uint64_t init_pf = (ctx->ring_bytes < kInitialRingPrefault) ? ctx->ring_bytes : kInitialRingPrefault;
    prefault_anon_pages(ctx->ring_mem, init_pf);
    ctx->ring_prefaulted = init_pf;
    prefault_anon_pages(ctx->idx_entries, (uint64_t)kSrawMaxIndexFrames * kSrawIndxEntryBytes);
    if (lt_row_mr > 0 && (uint64_t)lt_row_mr < 0xfffffffffffff000ULL) prefault_anon_pages(ctx->lt_row_buf, ctx->lt_row_buf_bytes);
    if (ctx->aud_idx_entries) prefault_anon_pages(ctx->aud_idx_entries, (uint64_t)kSrawMaxIndexFrames * kSrawIndxEntryBytes);
    if (ctx->aud_buf) prefault_anon_pages(ctx->aud_buf, (ctx->aud_cap < 2097152U) ? ctx->aud_cap : 2097152U);

    // Read Sony local clock for SMPTE timecode, BWF TimeReference, and clip timestamp
    LocalTime ltm;
    sraw_zero(&ltm, sizeof(ltm));
    if (g_host.mpr_base) {
        MprGetLtmFn get_ltm = (MprGetLtmFn)(g_host.mpr_base + 0x2cc8b8ULL);
        get_ltm(&ltm);
    }
    if (ltm.year < 2024U || ltm.year > 2100U) {
        ltm.year = 2026U; ltm.month = 12U; ltm.day = 27U;
    }
    {
        StrBuf dts;
        sb_init(dts, ctx->datetime_str, sizeof(ctx->datetime_str));
        sb_u32_pad(dts, ltm.year, 4); sb_ch(dts, '-');
        sb_u32_pad(dts, ltm.month, 2); sb_ch(dts, '-');
        sb_u32_pad(dts, ltm.day, 2); sb_ch(dts, ' ');
        sb_u32_pad(dts, ltm.hour, 2); sb_ch(dts, ':');
        sb_u32_pad(dts, ltm.min, 2); sb_ch(dts, ':');
        sb_u32_pad(dts, ltm.sec, 2);
    }
    uint32_t sec_of_day = (uint32_t)ltm.hour * 3600U + (uint32_t)ltm.min * 60U + (uint32_t)ltm.sec;
    ctx->bext_time_ref = (uint64_t)sec_of_day * 48000ULL;
    ctx->start_tc_bcd  = ((uint32_t)to_bcd(ltm.hour) << 24) |
                         ((uint32_t)to_bcd(ltm.min)  << 16) |
                         ((uint32_t)to_bcd(ltm.sec)  << 8);
    ctx->clip_uid      = fnv1a_64((const uint8_t *)ctx->datetime_str, 19U) ^ now_ns();

    if (g_stop_requested || (sim_mp4 && g_mpr_mp4_active == 0U)) {
        log_rec_err("MP4_STOPPED_EARLY", 0, (uint64_t)g_stop_requested);
        if (lt_row_mr > 0 && (uint64_t)lt_row_mr < 0xfffffffffffff000ULL) g_host.sc4(215, lt_row_mr, (long)ctx->lt_row_buf_bytes, 0, 0);
        if (ctx->aud_buf) g_host.sc4(215, (long)ctx->aud_buf, (long)aud_cap, 0, 0);
        if (ctx->aud_idx_entries) g_host.sc4(215, (long)ctx->aud_idx_entries, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        g_host.sc4(215, idx_mr, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        g_host.sc4(215, ring_mr, (long)ring_sz, 0, 0);
        g_host.sc4(215, sess_mr, (long)((sizeof(RecSession) + 4095ULL) & ~4095ULL), 0, 0);
        g_host.sc4(57, dma_fd, 0, 0, 0);
        shared_dmm_release();
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_stop_requested = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }

    int pcp_rc = 0;
    if (sim_mp4 && g_mpr_target_sraw_path[0]) {
        sraw_copy(ctx->sraw_path, g_mpr_target_sraw_path, sizeof(ctx->sraw_path));
        sraw_copy(ctx->wav_path,  g_mpr_target_wav_path,  sizeof(ctx->wav_path));
        sraw_copy(ctx->clip_name, g_mpr_target_clip_name, sizeof(ctx->clip_name));
        sraw_copy(ctx->wav_name,  g_mpr_target_wav_name,  sizeof(ctx->wav_name));
    } else {
        pcp_rc = prepare_clip_paths(drive, is_sd, sim_mp4, ctx->sraw_path, ctx->wav_path, ctx->clip_name, ctx->wav_name);
    }
    if (pcp_rc != 0) {
        log_rec_err("CLIP_DIR", pcp_rc, (uint64_t)(uint8_t)drive);
        if (lt_row_mr > 0 && (uint64_t)lt_row_mr < 0xfffffffffffff000ULL) g_host.sc4(215, lt_row_mr, (long)ctx->lt_row_buf_bytes, 0, 0);
        if (ctx->aud_buf) g_host.sc4(215, (long)ctx->aud_buf, (long)aud_cap, 0, 0);
        if (ctx->aud_idx_entries) g_host.sc4(215, (long)ctx->aud_idx_entries, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        g_host.sc4(215, idx_mr, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        g_host.sc4(215, ring_mr, (long)ring_sz, 0, 0);
        g_host.sc4(215, sess_mr, (long)((sizeof(RecSession) + 4095ULL) & ~4095ULL), 0, 0);
        g_host.sc4(57, dma_fd, 0, 0, 0);
        shared_dmm_release();
        g_host.show_toast("SRAW ERR: CLIP DIR FAILED", 2000U);
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }

    // Enter streaming VPG movie mode ONLY in standalone mode (in simultaneous MP4 mode, libmpr.so owns MovieRec/VPG!)
    if (!sim_mp4) {
        if (g_fsys.enter_movie_rec && g_fsys.enter_movie_rec(drive) == 0) ctx->mrec_entered = 1;
        if (g_fsys.pg_enter && g_fsys.pg_enter(drive) == 0) ctx->pg_entered = 1;
    }
    int opn_rc = 0;
    if (sim_mp4 && __sync_bool_compare_and_swap(&g_mpr_has_preopened_fd, 1U, 0U)) {
        ctx->sraw_fd = g_mpr_preopened_fd;
        g_mpr_preopened_fd = 0ULL;
    } else {
        opn_rc = g_fsys.open_fn(ctx->sraw_path, &ctx->sraw_fd, 6);
    }
    if (opn_rc != 0) {
        log_rec_err("FSYS_OPEN", opn_rc, ring_sz >> 20, ctx->sraw_path);
        if (ctx->pg_entered && g_fsys.pg_exit) g_fsys.pg_exit(drive);
        if (ctx->mrec_entered && g_fsys.exit_movie_rec) g_fsys.exit_movie_rec(drive);
        if (lt_row_mr > 0 && (uint64_t)lt_row_mr < 0xfffffffffffff000ULL) g_host.sc4(215, lt_row_mr, (long)ctx->lt_row_buf_bytes, 0, 0);
        if (ctx->aud_buf) g_host.sc4(215, (long)ctx->aud_buf, (long)aud_cap, 0, 0);
        if (ctx->aud_idx_entries) g_host.sc4(215, (long)ctx->aud_idx_entries, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        g_host.sc4(215, idx_mr, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
        g_host.sc4(215, ring_mr, (long)ring_sz, 0, 0);
        g_host.sc4(215, sess_mr, (long)((sizeof(RecSession) + 4095ULL) & ~4095ULL), 0, 0);
        g_host.sc4(57, dma_fd, 0, 0, 0);
        shared_dmm_release();
        g_host.show_toast("SRAW ERR: CARD BUSY / READ-ONLY", 2200U);
        cleanup_aborted_sim_preopen();
        g_simultaneous_mp4 = 0U;
        g_rec_state = 0U;
        update_hud_text();
        return 0;
    }

    // Push initial 4096-byte placeholder SRAW v3 header at stream offset 0
    uint32_t init_vfc_us = (ctx->fps_num > 0U) ? (uint32_t)((1000000ULL * ctx->fps_den) / ctx->fps_num) : 40000U;
    LiveCamMeta live_meta = query_live_camera_meta(ctx->fps_num, ctx->fps_den);
    build_sraw_v3_header(ctx->hdr4k, ctx->mode_key, ctx->raw_fmt, ctx->width, ctx->height, ctx->active_w, ctx->active_h,
                         ctx->frame_bytes, 0ULL, ctx->fps_num, ctx->fps_den, init_vfc_us,
                         ctx->start_tc_bcd, ctx->bext_time_ref, 0, ctx->slot_1based, ctx->is_sd,
                         ctx->clip_name, ctx->wav_name, ctx->datetime_str, 0ULL, ctx->clip_uid, 0U,
                         0ULL, 0ULL, 0U, &live_meta);
    ring_append(ctx, ctx->hdr4k, kSrawHdrBytes);

    // Spawn 4 MiB card writer thread, 48 kHz ADT audio thread, and (for SRAW LT) 3 NEON helper threads
    g_writer_finished = 0;
    uint64_t writer_tid = 0, audio_tid = 0;
    int have_audio_thread = 0;
    g_host.pthread_create_fn(&writer_tid, 0, sraw_writer_thread, ctx);
    if (ctx->aud_buf) {
        if (g_host.pthread_create_fn(&audio_tid, 0, sraw_audio_thread, ctx) == 0) {
            have_audio_thread = 1;
        }
    }

    // Dual-slot zero-tear VSYNC capture setup
    int dual_slot = (rinfo.dma_slot1 != 0ULL && rinfo.dma_slot1 != rinfo.dma_slot0);
    int direct_dma = rinfo.use_direct_pcidma;
    uint64_t slot_dma[2] = { rinfo.dma_slot0, dual_slot ? rinfo.dma_slot1 : rinfo.dma_slot0 };
    uint64_t prev_head[2] = { 0ULL, 0ULL };
    uint64_t probe_pa = dmm_pa + kDmmProbeOffset;
    uint8_t *probe_va = dmm_va + kDmmProbeOffset;

    uint32_t lt_worker_mask = 0U;
    int have_lt_worker[3] = { 0, 0, 0 };
    if (is_lt_raw_fmt(ctx->raw_fmt)) {
        // Unlock all 4 Cortex-A35 cores (CPU 0..3) via root /dev/cgroup/tasks + lock-free 16-row work-stealing!
        ctx->lt_s0_aff       = unlock_thread_cpus(0xFULL);
        uint32_t num_workers = 3U;
        ctx->lt_src_rdc6     = dmm_va + kDmmSlot0Offset;
        ctx->lt_cols_tile    = ctx->width / 64U;
        ctx->lt_rows_half    = ctx->height / 2U;
        ctx->lt_strips_total = 4U;

        for (uint32_t w = 0U; w < num_workers; ++w) {
            ctx->lt_args[w].ctx = ctx;
            ctx->lt_args[w].worker_idx = w;
            uint64_t wtid = 0;
            if (g_host.pthread_create_fn(&wtid, 0, sraw_lt_worker, &ctx->lt_args[w]) == 0) {
                have_lt_worker[w] = 1;
                lt_worker_mask |= (1U << (w + 1U));
                ++ctx->lt_workers_count;
            }
        }
    }

    for (int s = 0; s < (dual_slot ? 2 : 1); ++s) {
        g_host.inv_dcache(probe_va, kProbeBytes);
        if (fast_cp_read(dma_fd, direct_dma, slot_dma[s], probe_pa, kProbeBytes) == 0) {
            g_host.inv_dcache(probe_va, kProbeBytes);
            prev_head[s] = fnv1a_64(probe_va, kProbeBytes);
        }
    }

    g_rec_start_ns = now_ns();
    g_rec_state    = 2U; // RECORDING
    update_hud_text();
    uint64_t last_hud_ns = g_rec_start_ns;
    int dmm_buf_toggle = 0;
    uint32_t lt_seq = 0U;
    uint32_t nom_fps_int = (ctx->fps_den > 0U) ? (ctx->fps_num / ctx->fps_den) : 25U;
    uint64_t target_period_ns = (ctx->have_hw_fps && !ctx->is_sq_mode && ctx->fps_num > 0U)
                                    ? ((1000000000ULL * (uint64_t)ctx->fps_den) / (uint64_t)ctx->fps_num)
                                    : 0ULL;
    uint64_t vsync_period_ns = (nom_fps_int >= 95U)
                                   ? ((ctx->fps_den == 1001U) ? 8341667ULL : 10000000ULL)
                                   : ((ctx->fps_den == 1001U) ? 16683333ULL : 20000000ULL);
    uint64_t last_live_edge_ns = 0ULL;
    uint64_t last_trig_ns      = 0ULL;
    int      last_trig_slot    = -1;
    int      just_captured     = 0;
    uint64_t cadence_origin_ns = 0ULL;
    uint64_t cadence_step      = 0ULL;

    auto compute_cadence_target = [](uint64_t origin_ns, uint64_t step, uint32_t fnum, uint32_t fden) -> uint64_t {
        if (fnum == 0U) return origin_ns;
        uint64_t prod = step * (uint64_t)fden;
        uint64_t q    = prod / (uint64_t)fnum;
        uint64_t r    = prod % (uint64_t)fnum;
        return origin_ns + q * 1000000000ULL + (r * 1000000000ULL) / (uint64_t)fnum;
    };

    while (!g_stop_requested && ctx->writer_err == 0) {
        // Stop automatically if user leaves Movie mode (cur_sys != 3) or libmpr.so closes MP4
        if (g_host.appfw_base && *(volatile uint32_t *)(g_host.appfw_base + 0x7f721f8) != 3U) {
            break;
        }
        if (sim_mp4 && g_mpr_mp4_active == 0U) {
            break;
        }

        uint64_t tn = now_ns();
        if (tn > last_hud_ns + 250000000ULL) {
            last_hud_ns = tn;
            update_hud_text();
        }

        int triggered = -1;
        uint64_t trig_ns = 0ULL;

        // Post-encode dual-slot resync: DMA + NEON (~27 ms) often spans 1 intermediate 50/59.94 Hz VSYNC.
        // Reconcile both ping-pong slot hashes using the true VSYNC period instead of a stale post-encode timestamp!
        if (just_captured && dual_slot && last_trig_slot >= 0) {
            just_captured = 0;
            uint64_t cur_h[2] = { prev_head[0], prev_head[1] };
            for (int s = 0; s < 2; ++s) {
                g_host.inv_dcache(probe_va, kProbeBytes);
                if (fast_cp_read(dma_fd, direct_dma, slot_dma[s], probe_pa, kProbeBytes) == 0) {
                    g_host.inv_dcache(probe_va, kProbeBytes);
                    cur_h[s] = fnv1a_64(probe_va, kProbeBytes);
                }
            }
            int prev_read_slot = 1 - last_trig_slot;
            int chg_read = (cur_h[prev_read_slot] != prev_head[prev_read_slot]) ? 1 : 0;
            int chg_trig = (cur_h[last_trig_slot] != prev_head[last_trig_slot]) ? 1 : 0;
            if (chg_read && !chg_trig) {
                // Exactly 1 VSYNC elapsed while encoding: CP finished last_trig_slot and is now writing prev_read_slot
                prev_head[prev_read_slot] = cur_h[prev_read_slot];
                uint64_t now_chk = now_ns();
                uint64_t est_ns  = last_trig_ns + vsync_period_ns;
                if (est_ns > now_chk) est_ns = now_chk;
                triggered         = prev_read_slot;
                trig_ns           = est_ns;
                last_trig_slot    = triggered;
                last_trig_ns      = est_ns;
                last_live_edge_ns = 0ULL;
            } else if (chg_read && chg_trig) {
                uint64_t now_chk = now_ns();
                if (now_chk < last_trig_ns + vsync_period_ns + (vsync_period_ns >> 1)) {
                    // < 1.5 VSYNCs elapsed: last_trig_slot merely settled row 0; exactly 1 VSYNC occurred
                    prev_head[0]      = cur_h[0];
                    prev_head[1]      = cur_h[1];
                    uint64_t est_ns   = last_trig_ns + vsync_period_ns;
                    if (est_ns > now_chk) est_ns = now_chk;
                    triggered         = prev_read_slot;
                    trig_ns           = est_ns;
                    last_trig_slot    = triggered;
                    last_trig_ns      = est_ns;
                    last_live_edge_ns = 0ULL;
                } else {
                    // >= 2 VSYNCs elapsed while encoding: update both hashes and recover the 2-VSYNC frame if due
                    prev_head[0]      = cur_h[0];
                    prev_head[1]      = cur_h[1];
                    last_live_edge_ns = 0ULL;
                    uint64_t nv = (vsync_period_ns > 0ULL)
                                      ? ((now_chk - last_trig_ns + (vsync_period_ns >> 2)) / vsync_period_ns)
                                      : 2ULL;
                    if (nv == 2ULL) {
                        uint64_t est_ns = last_trig_ns + 2ULL * vsync_period_ns;
                        if (est_ns > now_chk) est_ns = now_chk;
                        triggered    = last_trig_slot; // CP wrapped back to last_trig_slot -> prev_read_slot just finished!
                        trig_ns      = est_ns;
                        last_trig_ns = est_ns;
                    } else {
                        continue;
                    }
                }
            } else if (!chg_read && chg_trig) {
                prev_head[last_trig_slot] = cur_h[last_trig_slot];
                last_live_edge_ns         = 0ULL;
            }
        }

        if (triggered < 0) {
            int first_s = (dual_slot && last_trig_slot >= 0) ? (1 - last_trig_slot) : 0;
            for (int step_s = 0; step_s < (dual_slot ? 2 : 1); ++step_s) {
                int s = dual_slot ? ((first_s + step_s) & 1) : 0;
                g_host.inv_dcache(probe_va, kProbeBytes);
                if (fast_cp_read(dma_fd, direct_dma, slot_dma[s], probe_pa, kProbeBytes) == 0) {
                    g_host.inv_dcache(probe_va, kProbeBytes);
                    uint64_t h = fnv1a_64(probe_va, kProbeBytes);
                    if (h != prev_head[s]) {
                        uint64_t edge_ns = now_ns();
                        prev_head[s] = h;
                        triggered    = s;
                        trig_ns      = edge_ns;
                        if (last_live_edge_ns != 0ULL && edge_ns > last_live_edge_ns) {
                            uint64_t dt_edge = edge_ns - last_live_edge_ns;
                            if (dt_edge >= 7500000ULL && dt_edge <= 46000000ULL) {
                                vsync_period_ns = (vsync_period_ns * 3ULL + dt_edge + 2ULL) >> 2;
                            }
                        }
                        last_live_edge_ns = edge_ns;
                        last_trig_slot    = s;
                        last_trig_ns      = edge_ns;
                        // Refresh the completed opposite slot hash (6 us) and re-latch settled row-0 hash on slot[s]
                        if (dual_slot) {
                            int other = 1 - s;
                            g_host.inv_dcache(probe_va, kProbeBytes);
                            if (fast_cp_read(dma_fd, direct_dma, slot_dma[other], probe_pa, kProbeBytes) == 0) {
                                g_host.inv_dcache(probe_va, kProbeBytes);
                                prev_head[other] = fnv1a_64(probe_va, kProbeBytes);
                            }
                            g_host.inv_dcache(probe_va, kProbeBytes);
                            if (fast_cp_read(dma_fd, direct_dma, slot_dma[s], probe_pa, kProbeBytes) == 0) {
                                g_host.inv_dcache(probe_va, kProbeBytes);
                                prev_head[s] = fnv1a_64(probe_va, kProbeBytes);
                            }
                        }
                        break;
                    }
                }
            }
        }

        if (triggered < 0) {
            sleep_us(350U);
            continue;
        }

        // Drift-free phase-locked VSYNC cadence gate: decimates 50/59.94/120 Hz VSYNCs to exact Base Recording FPS
        if (target_period_ns >= 15000000ULL) {
            if (cadence_step == 0ULL) {
                cadence_origin_ns = trig_ns;
                cadence_step      = 1ULL;
            } else {
                uint64_t next_target_ns = compute_cadence_target(cadence_origin_ns, cadence_step, ctx->fps_num, ctx->fps_den);
                uint64_t gate_margin_ns = (vsync_period_ns * 5ULL) >> 3; // 0.625 * T_vsync centers 2:2 and 3:2 pulldown windows
                if (trig_ns + gate_margin_ns < next_target_ns) {
                    continue;
                }
                if (trig_ns > next_target_ns + target_period_ns * 3ULL) {
                    cadence_origin_ns = trig_ns;
                    cadence_step      = 1ULL;
                } else {
                    ++cadence_step;
                }
            }
        }

        // CP is actively writing slot[triggered] -> read_slot = (1 - triggered) holds the completed frame!
        int read_slot = dual_slot ? (1 - triggered) : 0;
        uint64_t pre_read_hash = prev_head[read_slot];

        // Stream any newly arrived 48 kHz stereo PCM audio into the sequential .SRAW ring before checking video space
        flush_pending_audio_to_sraw_ring(ctx);

        // Check ring buffer space before full-frame DMA (+ 32 B hardware-timed ImuSample32 slot)
        uint64_t rec_bytes = (uint64_t)kSrawFrameHdrBytes + (uint64_t)ctx->max_frame_bytes + 32ULL;
        uint64_t used_ring = ctx->write_pos - ctx->disk_pos;
        if (used_ring + rec_bytes + (8ULL * 1024ULL * 1024ULL) > ctx->ring_bytes) {
            ++g_ring_drops;
            continue;
        }
        // Guard: if write_pos ever catches up to background pre-faulting on burst startup, fault 8 MiB ahead
        uint64_t pf_cur = ctx->ring_prefaulted;
        if (pf_cur < ctx->ring_bytes && ctx->write_pos + rec_bytes + 4194304ULL > pf_cur) {
            const uint64_t kStep = 8ULL * 1024ULL * 1024ULL;
            uint64_t chunk = ((ctx->ring_bytes - pf_cur) > kStep) ? kStep : (ctx->ring_bytes - pf_cur);
            prefault_anon_pages(ctx->ring_mem + pf_cur, chunk);
            __sync_synchronize();
            ctx->ring_prefaulted = pf_cur + chunk;
        }
        just_captured = 1;

        if ((ctx->idx_count & 7U) == 0U) {
            live_meta = query_live_camera_meta(ctx->fps_num, ctx->fps_den);
        }

        uint32_t dmm_off = (dual_ap_dmm && dmm_buf_toggle) ? kDmmSlot1Offset : kDmmSlot0Offset;
        dmm_buf_toggle ^= 1;
        uint64_t dst_pa = dmm_pa + dmm_off;
        uint8_t *dst_va = dmm_va + dmm_off;

        uint64_t f_ts_ns = now_ns();
        uint64_t frame_file_off = ctx->write_pos;
        uint64_t post_hash = 0ULL;
        uint32_t cur_frame_bytes = ctx->frame_bytes;

        if (is_lt_raw_fmt(ctx->raw_fmt)) {
            // Single-shot full-frame contiguous PCIe DMA (~11 ms, zero tear) + 4-core LDP Q burst NEON encode (~16-20 ms)
            uint64_t td0 = now_ns();
            if (fast_cp_read(dma_fd, direct_dma, slot_dma[read_slot], dst_pa, ctx->rdc6_frame_bytes) != 0) {
                continue;
            }
            g_host.inv_dcache(dst_va, ctx->rdc6_frame_bytes);
            uint64_t frame_dma_ns = now_ns() - td0;

            post_hash = fnv1a_64(dst_va, kProbeBytes);
            if (dual_slot && pre_read_hash != 0ULL && post_hash != pre_read_hash) {
                prev_head[read_slot] = post_hash;
                ++g_tear_drops;
                continue;
            }

            uint64_t t_enc0 = now_ns();
            ++lt_seq;
            ctx->lt_src_rdc6         = dst_va;
            ctx->lt_ring_payload_pos = frame_file_off + kSrawFrameHdrBytes;
            ctx->lt_rows_done        = 0U;
            ctx->lt_work_cursor      = ((uint64_t)lt_seq << 32);
            __sync_synchronize();
            if (lt_worker_mask != 0U) {
                ctx->lt_job_seq = lt_seq;
                __sync_synchronize();
                g_host.sc6(98 /* SYS_futex */, (long)&ctx->lt_job_seq, 129 /* FUTEX_WAKE_PRIVATE */, 4, 0, 0, 0);
            }
#if defined(__aarch64__)
            ctx->lt_s0_rows_total += lt_consume_work_rows(ctx, lt_seq);
#endif
            uint32_t spins = 0U;
            while (ctx->lt_rows_done < ctx->lt_rows_half) {
                if (++spins > 800U) sleep_us(30U);
                else __asm__ volatile("yield" ::: "memory");
            }

            uint32_t rdc7_hdr_bytes = 0U;
            uint32_t rdc7_unpadded_bytes = 0U;
            if (ctx->raw_fmt == 7U) {
                const uint32_t rows_h = ctx->lt_rows_half;
                rdc7_hdr_bytes = (16U + (rows_h + 1U) * 4U + 15U) & ~15U;
                sraw_zero(ctx->rdc7_hdr_buf, rdc7_hdr_bytes);
                ctx->rdc7_hdr_buf[0] = 'R';
                ctx->rdc7_hdr_buf[1] = 'D';
                ctx->rdc7_hdr_buf[2] = 'C';
                ctx->rdc7_hdr_buf[3] = '7';
                ctx->rdc7_hdr_buf[4] = 1U;
                ctx->rdc7_hdr_buf[5] = 0U;
                put_u16_le(ctx->rdc7_hdr_buf + 6,  (uint16_t)rows_h);
                put_u16_le(ctx->rdc7_hdr_buf + 8,  (uint16_t)ctx->lt_cols_tile);
                put_u16_le(ctx->rdc7_hdr_buf + 10, 0U);
                uint32_t cur_off = rdc7_hdr_bytes;
                for (uint32_t rh = 0U; rh < rows_h; ++rh) {
                    put_u32_le(ctx->rdc7_hdr_buf + 16U + rh * 4U, cur_off);
                    cur_off += ctx->lt_row_lens[rh];
                }
                put_u32_le(ctx->rdc7_hdr_buf + 16U + rows_h * 4U, cur_off);
                rdc7_unpadded_bytes = cur_off;
                cur_frame_bytes     = (cur_off + 15U) & ~15U;
                put_u32_le(ctx->rdc7_hdr_buf + 12, cur_frame_bytes);
            }

            if (ctx->idx_count == 0U) ctx->first_video_ns = f_ts_ns;
            ctx->last_video_ns = f_ts_ns;

            uint8_t fhdr[kSrawFrameHdrBytes];
            sraw_zero(fhdr, sizeof(fhdr));
            put_u32_le(fhdr + 0,  kSrawFrameMagic);
            put_u32_le(fhdr + 4,  ctx->idx_count);
            put_u32_le(fhdr + 8,  cur_frame_bytes);
            put_u16_le(fhdr + 12, 32U); // 32 B hardware-timed IMU/motion telemetry slot
            fhdr[14] = 1U;
            fhdr[15] = 1U;
            put_u64_le(fhdr + 16, f_ts_ns);
            put_u64_le(fhdr + 24, post_hash);
            put_u32_le(fhdr + 32, live_meta.iso);
            put_u32_le(fhdr + 36, live_meta.explicit_shutter ? live_meta.shutter_num : 0U);
            put_u32_le(fhdr + 40, live_meta.explicit_shutter ? live_meta.shutter_den : 0U);
            put_u32_le(fhdr + 44, live_meta.shutter_ang_mdeg);
            uint16_t f_meta_flags = (uint16_t)((live_meta.is_slog3 ? 1U : 0U) |
                                               ((live_meta.log_mode & 7U) << 1) |
                                               (live_meta.explicit_wb ? (1U << 4) : 0U) |
                                               (live_meta.explicit_shutter ? (1U << 5) : 0U));
            put_u16_le(fhdr + 48, f_meta_flags);
            put_u16_le(fhdr + 50, live_meta.explicit_wb ? (uint16_t)live_meta.wb_kelvin : 0U);
            put_u16_le(fhdr + 52, (uint16_t)(live_meta.f_number_x100 > 65535U ? 65535U : live_meta.f_number_x100));
            put_u16_le(fhdr + 54, (uint16_t)((live_meta.focal_length_x100 + 5U) / 10U)); // 0.1 mm units
            put_u32_le(fhdr + 56, (read_slot & 1) ? (1U << 3) : 0U);

            ImuSample32 imu_pkt;
            sraw_zero(&imu_pkt, sizeof(imu_pkt));
            imu_pkt.timestamp_ns = f_ts_ns;
            imu_pkt.ay = -9.80665f; // Upright camera gravity reference (m/s^2)

            if (ctx->raw_fmt == 7U) {
                uint64_t wcur = frame_file_off;
                ring_write_at(ctx, wcur, fhdr, kSrawFrameHdrBytes);
                wcur += kSrawFrameHdrBytes;
                ring_write_at(ctx, wcur, ctx->rdc7_hdr_buf, rdc7_hdr_bytes);
                wcur += rdc7_hdr_bytes;
                for (uint32_t rh = 0U; rh < ctx->lt_rows_half; ++rh) {
                    uint32_t rlen = ctx->lt_row_lens[rh];
                    if (rlen > 0U) {
                        ring_write_at(ctx, wcur, ctx->lt_row_buf + (uint64_t)rh * ctx->lt_row_stride, rlen);
                        wcur += rlen;
                    }
                }
                if (cur_frame_bytes > rdc7_unpadded_bytes) {
                    uint8_t zpad[16];
                    sraw_zero(zpad, sizeof(zpad));
                    uint32_t plen = cur_frame_bytes - rdc7_unpadded_bytes;
                    ring_write_at(ctx, wcur, zpad, plen);
                    wcur += plen;
                }
                ring_write_at(ctx, wcur, &imu_pkt, 32ULL);
                wcur += 32ULL;
                __sync_synchronize();
                ctx->write_pos = wcur;
            } else {
                ring_write_at(ctx, frame_file_off, fhdr, kSrawFrameHdrBytes);
                ring_write_at(ctx, frame_file_off + (uint64_t)kSrawFrameHdrBytes + (uint64_t)cur_frame_bytes, &imu_pkt, 32ULL);
                __sync_synchronize();
                ctx->write_pos = frame_file_off + (uint64_t)kSrawFrameHdrBytes + (uint64_t)cur_frame_bytes + 32ULL;
            }

            ctx->dma_total_ns    += frame_dma_ns;
            ctx->lt_enc_total_ns += (now_ns() - t_enc0);
        } else {
            if (fast_cp_read(dma_fd, direct_dma, slot_dma[read_slot], dst_pa, ctx->rdc6_frame_bytes) != 0) {
                continue;
            }
            g_host.inv_dcache(dst_va, ctx->rdc6_frame_bytes);
            ctx->dma_total_ns += (now_ns() - f_ts_ns);

            post_hash = fnv1a_64(dst_va, kProbeBytes);
            if (dual_slot && pre_read_hash != 0ULL && post_hash != pre_read_hash) {
                prev_head[read_slot] = post_hash;
                ++g_tear_drops;
                continue;
            }

            if (ctx->idx_count == 0U) ctx->first_video_ns = f_ts_ns;
            ctx->last_video_ns = f_ts_ns;

            uint8_t fhdr[kSrawFrameHdrBytes];
            sraw_zero(fhdr, sizeof(fhdr));
            put_u32_le(fhdr + 0,  kSrawFrameMagic);
            put_u32_le(fhdr + 4,  ctx->idx_count);
            put_u32_le(fhdr + 8,  ctx->frame_bytes);
            put_u16_le(fhdr + 12, 32U);
            fhdr[14] = 1U;
            fhdr[15] = 1U;
            put_u64_le(fhdr + 16, f_ts_ns);
            put_u64_le(fhdr + 24, post_hash);
            put_u32_le(fhdr + 32, live_meta.iso);
            put_u32_le(fhdr + 36, live_meta.explicit_shutter ? live_meta.shutter_num : 0U);
            put_u32_le(fhdr + 40, live_meta.explicit_shutter ? live_meta.shutter_den : 0U);
            put_u32_le(fhdr + 44, live_meta.shutter_ang_mdeg);
            uint16_t f_meta_flags = (uint16_t)((live_meta.is_slog3 ? 1U : 0U) |
                                               ((live_meta.log_mode & 7U) << 1) |
                                               (live_meta.explicit_wb ? (1U << 4) : 0U) |
                                               (live_meta.explicit_shutter ? (1U << 5) : 0U));
            put_u16_le(fhdr + 48, f_meta_flags);
            put_u16_le(fhdr + 50, live_meta.explicit_wb ? (uint16_t)live_meta.wb_kelvin : 0U);
            put_u16_le(fhdr + 52, (uint16_t)(live_meta.f_number_x100 > 65535U ? 65535U : live_meta.f_number_x100));
            put_u16_le(fhdr + 54, (uint16_t)((live_meta.focal_length_x100 + 5U) / 10U)); // 0.1 mm units
            put_u32_le(fhdr + 56, (read_slot & 1) ? (1U << 3) : 0U);

            ImuSample32 imu_pkt;
            sraw_zero(&imu_pkt, sizeof(imu_pkt));
            imu_pkt.timestamp_ns = f_ts_ns;
            imu_pkt.ay = -9.80665f;

            ring_append(ctx, fhdr, kSrawFrameHdrBytes);
            ring_append(ctx, dst_va, ctx->frame_bytes);
            ring_append(ctx, &imu_pkt, 32ULL);
        }

        if (ctx->idx_count < kSrawMaxIndexFrames) {
            uint8_t *ie = ctx->idx_entries + (uint64_t)ctx->idx_count * kSrawIndxEntryBytes;
            put_u64_le(ie + 0,  frame_file_off);
            put_u32_le(ie + 8,  cur_frame_bytes);
            put_u16_le(ie + 12, 32U);
            ie[14] = 1U;
            ie[15] = 1U;
            ctx->total_payload_bytes_sum += (uint64_t)cur_frame_bytes;
            ++ctx->idx_count;
            g_frames_written = ctx->idx_count;
        } else {
            break;
        }
    }

    // Transition to FINALIZING & shut down LT worker threads cleanly
    g_rec_state = 3U;
    update_hud_text();
    ctx->audio_stop      = 1;
    ctx->lt_workers_stop = 1;
    ++lt_seq;
    ctx->lt_job_seq = lt_seq;
    __sync_synchronize();
    g_host.sc6(98 /* SYS_futex */, (long)&ctx->lt_job_seq, 129 /* FUTEX_WAKE_PRIVATE */, 3, 0, 0, 0);
    for (uint32_t w = 0U; w < 3U; ++w) {
        if (have_lt_worker[w]) {
            while (!ctx->lt_worker_exited[w]) {
                sleep_us(500U);
            }
        }
    }

    // Keep exact configured camera Base Recording FPS when known; fall back to timestamp snapping only if unavailable
    if (!ctx->have_hw_fps && ctx->idx_count >= 4U && ctx->last_video_ns > ctx->first_video_ns) {
        uint64_t avg_ns = (ctx->last_video_ns - ctx->first_video_ns) / (uint64_t)(ctx->idx_count - 1U);
        snap_standard_fps(avg_ns, &ctx->fps_num, &ctx->fps_den);
    }
    if (ctx->raw_fmt == 7U && ctx->idx_count > 0U && ctx->total_payload_bytes_sum > 0ULL) {
        ctx->frame_bytes = (uint32_t)(ctx->total_payload_bytes_sum / (uint64_t)ctx->idx_count);
    }

    // Wait for audio thread to finish Phase 3 ADT shutdown and flush final trailing AUD3 packet into ring_mem
    if (have_audio_thread) {
        while (!ctx->audio_finished) {
            sleep_us(2000U);
        }
        flush_pending_audio_to_sraw_ring(ctx);
    }

    __sync_synchronize();
    ctx->capture_done = 1;

    // Wait for card writer thread to finish draining all 4 MiB video+audio chunks from ring buffer
    while (!g_writer_finished) {
        sleep_us(2000U);
    }

    // Signal hook_mpr_fsys_pg_exit that all 4 MiB aligned streaming writes are complete,
    // then wait for libmpr.so to complete Fsys_PGExit (g_mpr_pg_active == 0) before writing
    // our non-4MiB tail + A7M4INDX footer + seek(0) header!
    g_sraw_pg_stream_drained = 1U;
    __sync_synchronize();
    if (sim_mp4) {
        uint64_t wait_dl = now_ns() + 4000000000ULL;
        while (g_mpr_pg_active != 0U && now_ns() < wait_dl) {
            sleep_us(3000U);
        }
    }

    // Exit VPG & MovieRec streaming mode while disk_pos is an exact 4 MiB multiple,
    // then drain the final < 4 MiB stream tail, write companion .WAV (if <= 16 MiB), append A7M4INDX + A7S3AUDX, and patch byte-0 header!
    if (ctx->pg_entered && g_fsys.pg_exit) {
        g_fsys.pg_exit(drive);
        ctx->pg_entered = 0;
    }
    if (ctx->mrec_entered && g_fsys.exit_movie_rec) {
        g_fsys.exit_movie_rec(drive);
        ctx->mrec_entered = 0;
    }

    // Drain final < 4 MiB video/audio tail outside VPG
    {
        uint64_t wp = ctx->write_pos;
        uint64_t dp = ctx->disk_pos;
        uint64_t avail = (wp >= dp) ? (wp - dp) : 0ULL;
        while (avail > 0ULL && ctx->writer_err == 0) {
            uint64_t off = dp % ctx->ring_bytes;
            uint64_t chunk = ctx->ring_bytes - off;
            if (chunk > avail) chunk = avail;
            if (chunk > 1048576ULL) chunk = 1048576ULL;
            int wr = g_fsys.write_fn(ctx->sraw_fd, ctx->ring_mem + off, (uint32_t)chunk);
            if (wr != (int)chunk) {
                ctx->writer_err = -11;
                break;
            }
            dp += chunk;
            avail -= chunk;
            ctx->disk_pos = dp;
        }
    }

    // Compute exact video-synced audio trim & duration for both embedded AUD3 and companion BWF .WAV
    int wav_saved = 0;
    int has_any_saved_audio = 0;
    uint32_t aud_trim_bytes = 0U;
    uint64_t synced_aud_pcm_bytes = 0ULL;
    uint32_t wav_pcm_bytes = 0U;
    uint64_t total_aud_captured = ctx->aud_stream_pos;
    if (total_aud_captured == 0ULL) total_aud_captured = ctx->aud_write_pos;

    if (ctx->idx_count > 0U && ctx->writer_err == 0 && ctx->audio_ok && total_aud_captured >= 1920ULL) {
        if (ctx->first_video_ns > ctx->first_audio_ns && ctx->first_audio_ns > 0ULL) {
            uint64_t diff_ns = ctx->first_video_ns - ctx->first_audio_ns;
            if (diff_ns < 1500000000ULL) {
                uint32_t trim_frames = (uint32_t)((diff_ns * 48000ULL) / 1000000000ULL);
                if ((uint64_t)trim_frames * 4ULL < total_aud_captured) {
                    aud_trim_bytes = trim_frames * 4U;
                }
            }
        }
        uint64_t avail_pcm64 = (total_aud_captured - (uint64_t)aud_trim_bytes) & ~3ULL;
        uint64_t target_frames = ((uint64_t)ctx->idx_count * 48000ULL * (uint64_t)ctx->fps_den) /
                                 (uint64_t)(ctx->fps_num ? ctx->fps_num : 25U);
        uint64_t target_bytes64 = target_frames * 4ULL;
        synced_aud_pcm_bytes = (avail_pcm64 > target_bytes64 && target_bytes64 > 0ULL) ? target_bytes64 : avail_pcm64;
        if (ctx->aud_idx_count > 0U && synced_aud_pcm_bytes > 0ULL) {
            has_any_saved_audio = 1;
        }

        // Also write standalone companion BWF .WAV directly from RAM whenever entire take fits in 16 MiB (~87.4s)
        if (ctx->aud_buf && ctx->aud_write_pos <= (uint64_t)ctx->aud_cap && synced_aud_pcm_bytes > 0ULL) {
            wav_pcm_bytes = (uint32_t)synced_aud_pcm_bytes;
            if (aud_trim_bytes > 0U) {
                for (uint32_t i = 0; i < wav_pcm_bytes; ++i) {
                    ctx->aud_buf[i] = ctx->aud_buf[aud_trim_bytes + i];
                }
            }
            uint64_t wfd = 0;
            if (g_fsys.open_fn(ctx->wav_path, &wfd, 6) == 0) {
                build_bwf_wav_header_4096(ctx->whdr4k, wav_pcm_bytes, ctx->bext_time_ref, ctx->datetime_str);
                int ok_w = (g_fsys.write_fn(wfd, ctx->whdr4k, 4096U) == 4096);
                uint32_t rem = wav_pcm_bytes;
                const uint8_t *wp = ctx->aud_buf;
                while (ok_w && rem > 0U) {
                    uint32_t c = (rem > 1048576U) ? 1048576U : rem;
                    if (g_fsys.write_fn(wfd, wp, c) != (int)c) ok_w = 0;
                    wp += c;
                    rem -= c;
                }
                if (g_fsys.flush_fn) g_fsys.flush_fn(wfd);
                if (g_fsys.close_fn(wfd) == 0 && ok_w) {
                    wav_saved = 1;
                    has_any_saved_audio = 1;
                } else if (g_fsys.remove_fn) {
                    g_fsys.remove_fn(ctx->wav_path);
                }
            }
        }
    }

    // Append O(1) A7M4INDX video footer + O(1) A7S3AUDX unlimited audio footer at exact EOF, patch byte-0 header, and close .SRAW
    uint64_t index_offset = 0ULL;
    uint64_t aud_index_offset = 0ULL;
    uint32_t vfc_us = (ctx->fps_num > 0U) ? (uint32_t)((1000000ULL * ctx->fps_den) / ctx->fps_num) : 40000U;
    if (ctx->idx_count > 0U && ctx->writer_err == 0) {
        uint64_t eof_pos = ctx->disk_pos;
        uint64_t ent_bytes = (uint64_t)ctx->idx_count * kSrawIndxEntryBytes;
        uint64_t indx_fnv = fnv1a_64(ctx->idx_entries, ent_bytes);
        uint8_t ihdr[kSrawIndxHdrBytes];
        sraw_zero(ihdr, sizeof(ihdr));
        sraw_copy(ihdr + 0, "A7M4INDX", 8);
        put_u32_le(ihdr + 8,  1U);
        put_u32_le(ihdr + 12, ctx->idx_count);
        put_u32_le(ihdr + 16, kSrawIndxEntryBytes);
        put_u32_le(ihdr + 20, 0U);
        put_u64_le(ihdr + 24, indx_fnv);

        int idx_ok = (g_fsys.write_fn(ctx->sraw_fd, ihdr, kSrawIndxHdrBytes) == (int)kSrawIndxHdrBytes);
        uint64_t rem = ent_bytes;
        uint64_t off = 0ULL;
        while (idx_ok && rem > 0ULL) {
            uint32_t c = (rem > 1048576ULL) ? 1048576U : (uint32_t)rem;
            if (g_fsys.write_fn(ctx->sraw_fd, ctx->idx_entries + off, c) != (int)c) idx_ok = 0;
            off += c;
            rem -= c;
        }
        if (idx_ok) {
            index_offset = eof_pos;
            eof_pos += kSrawIndxHdrBytes + ent_bytes;
        }

        if (idx_ok && ctx->aud_idx_entries && ctx->aud_idx_count > 0U && synced_aud_pcm_bytes > 0ULL) {
            uint64_t aent_bytes = (uint64_t)ctx->aud_idx_count * kSrawIndxEntryBytes;
            uint64_t aindx_fnv = fnv1a_64(ctx->aud_idx_entries, aent_bytes);
            uint8_t ahdr[kSrawIndxHdrBytes];
            sraw_zero(ahdr, sizeof(ahdr));
            sraw_copy(ahdr + 0, "A7S3AUDX", 8);
            put_u32_le(ahdr + 8,  1U);
            put_u32_le(ahdr + 12, ctx->aud_idx_count);
            put_u32_le(ahdr + 16, kSrawIndxEntryBytes);
            put_u32_le(ahdr + 20, aud_trim_bytes);
            put_u64_le(ahdr + 24, aindx_fnv);

            int aidx_ok = (g_fsys.write_fn(ctx->sraw_fd, ahdr, kSrawIndxHdrBytes) == (int)kSrawIndxHdrBytes);
            uint64_t arem = aent_bytes;
            uint64_t aoff = 0ULL;
            while (aidx_ok && arem > 0ULL) {
                uint32_t c = (arem > 1048576ULL) ? 1048576U : (uint32_t)arem;
                if (g_fsys.write_fn(ctx->sraw_fd, ctx->aud_idx_entries + aoff, c) != (int)c) aidx_ok = 0;
                aoff += c;
                arem -= c;
            }
            if (aidx_ok) {
                aud_index_offset = eof_pos;
            }
        }

        uint64_t seek_pos = 0ULL;
        if (g_fsys.seek_fn(ctx->sraw_fd, 0LL, 0, &seek_pos) == 0) {
            live_meta = query_live_camera_meta(ctx->fps_num, ctx->fps_den);
            build_sraw_v3_header(ctx->hdr4k, ctx->mode_key, ctx->raw_fmt, ctx->width, ctx->height, ctx->active_w, ctx->active_h,
                                 ctx->frame_bytes, (uint64_t)ctx->idx_count, ctx->fps_num, ctx->fps_den,
                                 vfc_us, ctx->start_tc_bcd, ctx->bext_time_ref,
                                 has_any_saved_audio, ctx->slot_1based, ctx->is_sd,
                                 ctx->clip_name, wav_saved ? ctx->wav_name : "", ctx->datetime_str,
                                 index_offset, ctx->clip_uid, g_ring_drops,
                                 aud_index_offset, synced_aud_pcm_bytes, aud_trim_bytes, &live_meta);
            g_fsys.write_fn(ctx->sraw_fd, ctx->hdr4k, kSrawHdrBytes);
        }
        if (g_fsys.flush_fn) g_fsys.flush_fn(ctx->sraw_fd);
        g_fsys.close_fn(ctx->sraw_fd);
    } else {
        g_fsys.close_fn(ctx->sraw_fd);
        if (g_fsys.remove_fn) g_fsys.remove_fn(ctx->sraw_path);
    }
    g_sraw_file_closed = 1U;
    __sync_synchronize();

    // Log session summary to /tmp/jiritsu/sraw-status.txt & show OSD toast
    {
        uint64_t avg_dma_us = (ctx->idx_count > 0U)
                                  ? ((ctx->dma_total_ns / 1000ULL) / (uint64_t)ctx->idx_count)
                                  : 0ULL;
        uint64_t avg_enc_us = (ctx->idx_count > 0U && is_lt_raw_fmt(ctx->raw_fmt))
                                  ? ((ctx->lt_enc_total_ns / 1000ULL) / (uint64_t)ctx->idx_count)
                                  : 0ULL;
        char sbuf[512];
        StrBuf sb;
        sb_init(sb, sbuf, sizeof(sbuf));
        sb_str(sb, "REC_DONE path=");
        sb_str(sb, ctx->sraw_path);
        sb_str(sb, " sim_mp4=");
        sb_u64(sb, (uint64_t)sim_mp4);
        sb_str(sb, " fmt=");
        sb_u64(sb, ctx->raw_fmt);
        sb_str(sb, " frames=");
        sb_u64(sb, ctx->idx_count);
        sb_str(sb, " geom=");
        sb_u64(sb, ctx->width); sb_ch(sb, 'x'); sb_u64(sb, ctx->height);
        sb_str(sb, " active=");
        sb_u64(sb, ctx->active_w); sb_ch(sb, 'x'); sb_u64(sb, ctx->active_h);
        sb_str(sb, " fbytes=");
        sb_u64(sb, ctx->frame_bytes);
        sb_str(sb, " fps=");
        sb_u64(sb, ctx->fps_num); sb_ch(sb, '/'); sb_u64(sb, ctx->fps_den);
        sb_str(sb, " dma_us=");
        sb_u64(sb, avg_dma_us);
        sb_str(sb, " enc_us=");
        sb_u64(sb, avg_enc_us);
        sb_str(sb, " tot_us=");
        sb_u64(sb, avg_dma_us + avg_enc_us);
        sb_str(sb, " aff=");
        sb_u64(sb, (uint64_t)ctx->lt_s0_aff);
        sb_ch(sb, '/');
        sb_u64(sb, (uint64_t)ctx->lt_w2_aff);
        sb_str(sb, " s0r=");
        sb_u64(sb, ctx->idx_count ? (ctx->lt_s0_rows_total / ctx->idx_count) : 0ULL);
        sb_str(sb, " wk=");
        sb_u64(sb, ctx->lt_workers_count);
        sb_str(sb, " drops=");
        sb_u64(sb, g_ring_drops);
        sb_str(sb, " tears=");
        sb_u64(sb, g_tear_drops);
        sb_str(sb, " aud_emb=");
        sb_u64(sb, (aud_index_offset > 0ULL) ? synced_aud_pcm_bytes : 0ULL);
        sb_str(sb, " wav=");
        sb_u64(sb, wav_saved ? wav_pcm_bytes : 0U);
        sb_str(sb, " iso=");
        sb_u64(sb, live_meta.iso);
        sb_str(sb, " sh=");
        sb_u64(sb, live_meta.shutter_num); sb_ch(sb, '/'); sb_u64(sb, live_meta.shutter_den);
        sb_str(sb, " wb=");
        sb_u64(sb, live_meta.wb_kelvin);
        sb_str(sb, " slog3=");
        sb_u64(sb, (uint64_t)live_meta.is_slog3);
        sb_str(sb, " err=");
        sb_u64(sb, (uint64_t)(uint32_t)(-ctx->writer_err));
        sb_ch(sb, '\n');
        write_status_file(sb.buf, (uint32_t)sb.len);

        sraw_copy(g_last_clip, ctx->clip_name, 32U);
        char tbuf[64];
        StrBuf tsb;
        sb_init(tsb, tbuf, sizeof(tbuf));
        if (ctx->idx_count > 0U && ctx->writer_err == 0) {
            sb_str(tsb, is_lt_raw_fmt(ctx->raw_fmt) ? "SAVED LT " : "SAVED HQ ");
            sb_ch(tsb, drive);
            sb_ch(tsb, ':');
            sb_str(tsb, ctx->clip_name);
            sb_str(tsb, " (");
            sb_u64(tsb, ctx->idx_count);
            sb_str(tsb, "F)");
        } else {
            sb_str(tsb, "SRAW REC ABORTED");
        }
        g_host.show_toast(tsb.buf, 2400U);
    }

    // Release all session allocations
    if (lt_row_mr > 0 && (uint64_t)lt_row_mr < 0xfffffffffffff000ULL) g_host.sc4(215, lt_row_mr, (long)ctx->lt_row_buf_bytes, 0, 0);
    if (ctx->aud_buf) g_host.sc4(215, (long)ctx->aud_buf, (long)aud_cap, 0, 0);
    if (ctx->aud_idx_entries) g_host.sc4(215, (long)ctx->aud_idx_entries, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
    g_host.sc4(215, idx_mr, (long)(kSrawMaxIndexFrames * kSrawIndxEntryBytes), 0, 0);
    g_host.sc4(215, ring_mr, (long)ring_sz, 0, 0);
    g_host.sc4(215, sess_mr, (long)((sizeof(RecSession) + 4095ULL) & ~4095ULL), 0, 0);
    if (dma_fd >= 0) g_host.sc4(57, dma_fd, 0, 0, 0);
    shared_dmm_release();

    g_simultaneous_mp4 = 0U;
    g_stop_requested = 0U;
    g_rec_state = 0U;
    update_hud_text();
    return 0;
}

// ==================== In-Camera 12-bit .SRAW Video Player (LCD / EVF OSD) ====================

static volatile uint32_t g_player_state      = 0U; // 0=OFF, 1=STARTING, 2=ACTIVE, 3=STOPPING
static volatile uint32_t g_player_stop_req   = 0U;
static volatile uint32_t g_player_playing    = 1U;
static volatile int32_t  g_player_step_delta = 0;
static volatile int32_t  g_player_clip_delta = 0;
static volatile uint32_t g_player_view_mode  = 0U; // 0=Rec.709, 1=S-Log3, 2=False Color, 3=Rec.709+Waveform

// Freestanding IEEE-754 math helpers for LUT initialization (zero libm external symbols)
static inline float sraw_fast_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
#if defined(__aarch64__)
    float r;
    __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
    return r;
#else
    union { float f; uint32_t u; } v = { x };
    v.u = 0x1fbd1df5U + (v.u >> 1);
    float g = v.f;
    for (int i = 0; i < 4; ++i) g = 0.5f * (g + x / g);
    return g;
#endif
}

static inline float sraw_fast_lnf(float x) {
    if (x <= 1e-12f) return -27.631021f;
    union { float f; uint32_t u; } v = { x };
    int exp2 = (int)((v.u >> 23) & 0xffU) - 127;
    v.u = (v.u & 0x007fffffU) | 0x3f800000U; // m in [1.0, 2.0)
    float m = v.f;
    if (m > 1.41421356f) {
        m *= 0.5f;
        ++exp2;
    }
    float t = (m - 1.0f) / (m + 1.0f);
    float t2 = t * t;
    float ln_m = 2.0f * t * (1.0f + t2 * (0.33333333f + t2 * (0.20000000f + t2 * 0.14285714f)));
    return ln_m + (float)exp2 * 0.69314718f;
}

static inline float sraw_fast_expf(float x) {
    if (x < -20.0f) return 0.0f;
    if (x >  20.0f) x = 20.0f;
    float fx = x * 1.44269504f; // x / ln(2)
    int k = (fx >= 0.0f) ? (int)(fx + 0.5f) : (int)(fx - 0.5f);
    float r = x - (float)k * 0.69314718f;
    float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.04166667f + r * 0.00833333f))));
    union { uint32_t u; float f; } s;
    int ek = k + 127;
    if (ek <= 0) return 0.0f;
    if (ek >= 255) ek = 254;
    s.u = (uint32_t)ek << 23;
    return p * s.f;
}

static inline int fsys_pread_all(uint64_t fd, void *dst, uint32_t total_len, uint64_t file_off) {
    if (!g_fsys.ok || !g_fsys.seek_fn || !g_fsys.read_fn) return -1;
    uint64_t out_pos = 0ULL;
    if (g_fsys.seek_fn(fd, (int64_t)file_off, 0, &out_pos) != 0) return -2;
    uint8_t *p = (uint8_t *)dst;
    uint32_t rem = total_len;
    while (rem > 0U) {
        uint32_t req = (rem > kAlignedIoChunk) ? kAlignedIoChunk : rem;
        int got = g_fsys.read_fn(fd, p, req);
        if (got <= 0) return -3;
        p += (uint32_t)got;
        rem -= (uint32_t)got;
    }
    return 0;
}

struct PlayerClipEntry {
    char path[80];
    char name[20];
};

struct PlayerRdc7Half {
    int32_t g_lo[32], g_mid[32], g_hi[32];
    int32_t dc_b12[32];
    uint8_t b_mode, c_mode;
};

struct PlayerSession {
    alignas(8) uint16_t fb[640 * 480];
    alignas(8) uint8_t  y_buf[640 * 428];
    alignas(8) uint16_t hist_buf[256 * 100];
    uint16_t            inv_lin12[4097];
    uint8_t             tone_709_u8[4096];
    uint8_t             tone_slog3_u8[4096];
    uint8_t             imin_gather[32][32];
    uint8_t             hdr4k[4096];
    PlayerRdc7Half      rdc7_h0[128];
    PlayerRdc7Half      rdc7_h1[128];
    uint16_t            rdc7_r[4096];
    uint16_t            rdc7_gr[4096];
    uint16_t            rdc7_gb[4096];
    uint16_t            rdc7_b[4096];

    PlayerClipEntry     clips[128];
    uint32_t            clip_count;
    int32_t             cur_clip_idx;

    uint64_t            fd;
    int                 fd_open;
    uint32_t            width;
    uint32_t            height;
    uint32_t            active_w;
    uint32_t            active_h;
    uint32_t            raw_fmt;
    uint32_t            fps_num;
    uint32_t            fps_den;
    uint32_t            header_size;
    uint32_t            frame_hdr_size;
    uint32_t            black_level;
    uint32_t            white_level;
    uint32_t            color_hint;
    uint32_t            wb_kelvin;
    uint32_t            iso;
    uint32_t            shutter_num;
    uint32_t            shutter_den;
    uint32_t            shutter_ang_mdeg;
    uint32_t            start_tc_bcd;
    uint32_t            total_frames;

    uint8_t            *frame_buf;
    uint64_t            frame_buf_cap;
    uint8_t            *idx_buf;
    uint64_t            idx_buf_cap;
};

static void player_init_static_luts(PlayerSession *ps) {
    for (int im = 0; im < 32; ++im) {
        for (int k = 0; k < 32; ++k) {
            ps->imin_gather[im][k] = (uint8_t)((k < im) ? k : ((k == im) ? 31 : (k - 1)));
        }
    }
    for (uint32_t c = 0U; c < 4096U; ++c) {
        float x = (float)c * (1.0f / 4095.0f);

        // Rec.709 with smooth highlight shoulder
        float xs = (x <= 0.80f) ? x : (0.80f + 0.40f * sraw_fast_lnf(1.0f + (x - 0.80f) * 2.5f));
        float r709 = 0.0f;
        if (xs > 0.0f) {
            if (xs < 0.01805397f) {
                r709 = 4.5f * xs;
            } else {
                // xs^0.45 = sqrt(xs) * exp(-0.05 * ln(xs))
                float p45 = sraw_fast_sqrtf(xs) * sraw_fast_expf(-0.05f * sraw_fast_lnf(xs));
                r709 = 1.0992968f * p45 - 0.0992968f;
            }
        }
        int v709 = (int)(r709 * 255.0f + 0.5f);
        if (v709 < 0) v709 = 0;
        if (v709 > 255) v709 = 255;
        ps->tone_709_u8[c] = (uint8_t)v709;

        // Sony S-Log3 curve
        float sl3 = 0.0f;
        if (x >= 0.01125000f) {
            float log10_v = sraw_fast_lnf((x + 0.01f) * (1.0f / 0.19f)) * 0.43429448f;
            sl3 = (420.0f + log10_v * 261.5f) * (1.0f / 1023.0f);
        } else {
            sl3 = (x * ((171.210295f - 95.0f) / 0.01125000f) + 95.0f) * (1.0f / 1023.0f);
        }
        int vs3 = (int)(sl3 * 255.0f + 0.5f);
        if (vs3 < 0) vs3 = 0;
        if (vs3 > 255) vs3 = 255;
        ps->tone_slog3_u8[c] = (uint8_t)vs3;
    }
}

static void player_rebuild_compand_lut(PlayerSession *ps) {
    uint32_t blk = (ps->black_level < 16384U) ? ps->black_level : 512U;
    uint32_t wht = (ps->white_level > blk + 1024U) ? ps->white_level : 65535U;
    uint32_t rng = wht - blk;
    for (uint32_t i = 0U; i <= 4096U; ++i) {
        // ax2 = i * 8 -> x = ax2 / 2 = i * 4
        uint32_t y = 0U;
        if (i < 1024U)      y = i;
        else if (i < 1536U) y = 1024U + (i - 1024U) * 2U;
        else if (i < 2048U) y = 2048U + (i - 1536U) * 4U;
        else if (i < 2560U) y = 4096U + (i - 2048U) * 8U;
        else if (i < 3072U) y = 8192U + (i - 2560U) * 16U;
        else if (i < 3584U) y = 16384U + (i - 3072U) * 32U;
        else                y = 32768U + (i - 3584U) * 64U;
        if (y > 65535U) y = 65535U;
        uint32_t lin12 = 0U;
        if (y > blk) {
            lin12 = ((y - blk) * 4095U) / rng;
            if (lin12 > 4095U) lin12 = 4095U;
        }
        ps->inv_lin12[i] = (uint16_t)lin12;
    }
}

static uint32_t player_scan_clips(PlayerSession *ps) {
    ps->clip_count = 0U;
    ensure_apis_resolved();
    if (!g_fsys.ok || !g_fsys.get_drives || !g_fsys.open_fn) return 0U;

    uint32_t mask = g_fsys.get_drives();
    if (mask == 0U) return 0U;

    // Remember last recorded clip index if any (e.g. "C0005.SRAW" -> 5)
    uint32_t hint_max_idx = 16U;
    if (g_last_clip[0] == 'C') {
        uint32_t v = 0U;
        for (int k = 1; k <= 4 && g_last_clip[k] >= '0' && g_last_clip[k] <= '9'; ++k) {
            v = v * 10U + (uint32_t)(g_last_clip[k] - '0');
        }
        if (v + 8U > hint_max_idx) hint_max_idx = v + 8U;
    }

    for (int i = 0; i < 26 && ps->clip_count < 128U; ++i) {
        if (!(mask & (1U << i))) continue;
        char drv = (char)('A' + i);
        if (get_drive_slot0(drv) < 0) continue;

        static const char *const kDirs[2] = { ":/PRIVATE/M4ROOT/CLIP", ":/M4ROOT/CLIP" };
        for (int d = 0; d < 2 && ps->clip_count < 128U; ++d) {
            uint32_t miss_streak = 0U;
            for (uint32_t idx = 1U; idx <= 999U && ps->clip_count < 128U; ++idx) {
                char cpath[80];
                StrBuf sb;
                sb_init(sb, cpath, sizeof(cpath));
                sb_ch(sb, drv);
                sb_str(sb, kDirs[d]);
                sb_str(sb, "/C");
                sb_u32_pad(sb, idx, 4);
                sb_str(sb, ".SRAW");

                uint64_t tfd = 0ULL;
                if (g_fsys.open_fn(cpath, &tfd, 1) == 0) {
                    g_fsys.close_fn(tfd);
                    PlayerClipEntry &ce = ps->clips[ps->clip_count++];
                    sraw_copy(ce.path, cpath, sizeof(ce.path));
                    StrBuf nsb;
                    sb_init(nsb, ce.name, sizeof(ce.name));
                    sb_ch(nsb, drv);
                    sb_str(nsb, ":C");
                    sb_u32_pad(nsb, idx, 4);
                    sb_str(nsb, ".SRAW");
                    miss_streak = 0U;
                } else {
                    ++miss_streak;
                    if (idx >= hint_max_idx && miss_streak >= 20U) {
                        break;
                    }
                }
            }
        }
    }
    return ps->clip_count;
}

static void player_close_clip(PlayerSession *ps) {
    if (ps->fd_open) {
        g_fsys.close_fn(ps->fd);
        ps->fd_open = 0;
        ps->fd = 0ULL;
    }
    ps->total_frames = 0U;
}

static int player_open_clip(PlayerSession *ps, int32_t clip_idx) {
    player_close_clip(ps);
    if (ps->clip_count == 0U) return -1;
    if (clip_idx < 0) clip_idx = (int32_t)ps->clip_count - 1;
    if (clip_idx >= (int32_t)ps->clip_count) clip_idx = 0;
    ps->cur_clip_idx = clip_idx;

    if (g_fsys.open_fn(ps->clips[clip_idx].path, &ps->fd, 1) != 0) {
        return -2;
    }
    ps->fd_open = 1;

    if (fsys_pread_all(ps->fd, ps->hdr4k, 4096U, 0ULL) != 0) {
        player_close_clip(ps);
        return -3;
    }
    const uint8_t *h = ps->hdr4k;
    int magic_ok = ((h[0] == 'A' && h[1] == '7' && (h[2] == 'S' || h[2] == 'M') && (h[3] == '3' || h[3] == '4') &&
                     h[4] == 'S' && h[5] == 'R' && h[6] == 'A' && h[7] == 'W') ||
                    (h[0] == 'S' && h[1] == 'O' && h[2] == 'N' && h[3] == 'Y' &&
                     h[4] == 'S' && h[5] == 'R' && h[6] == 'A' && h[7] == 'W'));
    if (!magic_ok || get_u32_le(h + 8) != 3U) {
        player_close_clip(ps);
        return -4;
    }

    ps->width            = get_u32_le(h + 16);
    ps->height           = get_u32_le(h + 20);
    ps->active_w         = get_u32_le(h + 24);
    ps->active_h         = get_u32_le(h + 28);
    ps->raw_fmt          = get_u32_le(h + 48);
    ps->fps_num          = get_u32_le(h + 52);
    ps->fps_den          = get_u32_le(h + 56);
    ps->header_size      = get_u32_le(h + 64);
    ps->frame_hdr_size   = get_u32_le(h + 68);
    ps->black_level      = get_u32_le(h + 76);
    ps->white_level      = get_u32_le(h + 80);
    ps->color_hint       = get_u32_le(h + 88);
    ps->start_tc_bcd     = get_u32_le(h + 100);
    ps->wb_kelvin        = get_u32_le(h + 124);
    uint64_t index_off   = get_u64_le(h + 264);
    ps->iso              = get_u32_le(h + 340);
    ps->shutter_num      = get_u32_le(h + 344);
    ps->shutter_den      = get_u32_le(h + 348);
    ps->shutter_ang_mdeg = get_u32_le(h + 356);

    if (ps->width < 64U || ps->width > 8192U || ps->height < 64U || ps->height > 8192U) {
        player_close_clip(ps);
        return -5;
    }
    if (ps->active_w == 0U || ps->active_w > ps->width) ps->active_w = ps->width;
    if (ps->active_h == 0U || ps->active_h > ps->height) ps->active_h = ps->height;
    if (ps->fps_num == 0U || ps->fps_den == 0U) { ps->fps_num = 25U; ps->fps_den = 1U; }
    if (ps->header_size < 416U || ps->header_size > 65536U) ps->header_size = 4096U;
    if (ps->frame_hdr_size < 64U || ps->frame_hdr_size > 4096U) ps->frame_hdr_size = 64U;
    if (ps->wb_kelvin < 2000U || ps->wb_kelvin > 12000U) ps->wb_kelvin = 5500U;
    if (ps->iso == 0U) ps->iso = 800U;
    if (ps->shutter_num == 0U || ps->shutter_den == 0U) { ps->shutter_num = 1U; ps->shutter_den = 50U; }

    player_rebuild_compand_lut(ps);

    // 1. Try O(1) A7M4INDX / A7S3INDX footer index
    int got_index = 0;
    if (index_off >= ps->header_size) {
        uint8_t ihdr[32];
        if (fsys_pread_all(ps->fd, ihdr, 32U, index_off) == 0 &&
            ihdr[4] == 'I' && ihdr[5] == 'N' && ihdr[6] == 'D' && ihdr[7] == 'X') {
            uint32_t cnt = get_u32_le(ihdr + 12);
            uint32_t esz = get_u32_le(ihdr + 16);
            if (esz == 16U && cnt > 0U && cnt <= kSrawMaxIndexFrames) {
                uint32_t bytes = cnt * 16U;
                if (fsys_pread_all(ps->fd, ps->idx_buf, bytes, index_off + 32ULL) == 0) {
                    ps->total_frames = cnt;
                    got_index = 1;
                }
            }
        }
    }

    // 2. Sequential FRM3/AUD3 power-loss scan fallback
    if (!got_index) {
        uint64_t off = ps->header_size;
        uint32_t cnt = 0U;
        uint8_t chdr[16];
        while (cnt < kSrawMaxIndexFrames) {
            if (fsys_pread_all(ps->fd, chdr, 16U, off) != 0) break;
            uint32_t mg = get_u32_le(chdr + 0);
            if (mg == kSrawFrameMagic) {
                uint32_t plen = get_u32_le(chdr + 8);
                uint16_t glen = (uint16_t)(chdr[12] | ((uint16_t)chdr[13] << 8));
                if (plen == 0U || plen > ps->frame_buf_cap) break;
                uint8_t *ie = ps->idx_buf + (uint64_t)cnt * 16ULL;
                put_u64_le(ie + 0, off);
                put_u32_le(ie + 8, plen);
                put_u16_le(ie + 12, glen);
                ie[14] = chdr[14];
                ie[15] = chdr[15];
                ++cnt;
                off += (uint64_t)ps->frame_hdr_size + (uint64_t)plen + (uint64_t)glen;
            } else if (mg == kSrawAudioMagic) {
                uint32_t alen = get_u32_le(chdr + 8);
                uint16_t plen = (uint16_t)(chdr[12] | ((uint16_t)chdr[13] << 8));
                if (alen == 0U || alen > (16U << 20)) break;
                off += (uint64_t)ps->frame_hdr_size + (uint64_t)alen + (uint64_t)plen;
            } else {
                break;
            }
        }
        ps->total_frames = cnt;
    }

    if (ps->total_frames == 0U) {
        player_close_clip(ps);
        return -6;
    }
    return 0;
}

static inline void player_decode_rdc4_half30_lin12(
    const PlayerSession *ps,
    const uint8_t in30[30],
    uint16_t out_a32[32],
    uint16_t out_b32[32])
{
    static const int32_t kScale14X2[16] = {
        2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384
    };
    static const uint8_t kLut4_255[16] = {
        0, 18, 33, 48, 65, 81, 96, 112, 129, 145, 160, 176, 193, 209, 224, 240
    };
    static const uint8_t kLut2_127[4] = { 16, 47, 75, 104 };
    static const uint8_t kLut1_127[4] = { 32, 32, 82,  82 };

    uint32_t b_hdr = (uint32_t)in30[0] | ((uint32_t)in30[1] << 8) | ((uint32_t)in30[2] << 16);
    uint32_t b_imin   = b_hdr & 31U;
    int32_t  b_b14_x2 = (int32_t)(((b_hdr >> 5) & 0x3FFFU) << 1);
    int32_t  b_scale  = kScale14X2[(b_hdr >> 19) & 0xFU];

    uint32_t a_hdr = (uint32_t)in30[3] | ((uint32_t)in30[4] << 8) | ((uint32_t)in30[5] << 16);
    uint32_t a_imin   = (a_hdr >> 1) & 31U;
    int32_t  a_b14_x2 = (int32_t)(((a_hdr >> 6) & 0x3FFFU) << 1);
    int32_t  a_scale  = kScale14X2[(a_hdr >> 20) & 0xFU];

    uint8_t vb32[32];
    for (int i = 0; i < 16; ++i) {
        uint8_t b = in30[6 + i];
        vb32[i * 2 + 0] = kLut4_255[b & 0xFU];
        if (i * 2 + 1 < 31) vb32[i * 2 + 1] = kLut4_255[b >> 4];
    }
    vb32[31] = 0U;

    uint8_t va32[32];
    for (int i = 0; i < 8; ++i) {
        uint8_t b = in30[22 + i];
        va32[i * 4 + 0] = ((i & 1) == 0) ? kLut1_127[(b >> 0) & 3U] : kLut2_127[(b >> 0) & 3U];
        va32[i * 4 + 1] = kLut2_127[(b >> 2) & 3U];
        va32[i * 4 + 2] = kLut2_127[(b >> 4) & 3U];
        va32[i * 4 + 3] = kLut2_127[(b >> 6) & 3U];
    }
    va32[31] = 0U;

    const uint8_t *ga = ps->imin_gather[a_imin];
    const uint8_t *gb = ps->imin_gather[b_imin];
    for (int k = 0; k < 32; ++k) {
        int32_t ax2 = a_b14_x2 + (int32_t)va32[ga[k]] * a_scale;
        int32_t bx2 = b_b14_x2 + (int32_t)vb32[gb[k]] * b_scale;
        if (ax2 < 0) ax2 = 0; else if (ax2 > 32768) ax2 = 32768;
        if (bx2 < 0) bx2 = 0; else if (bx2 > 32768) bx2 = 32768;
        out_a32[k] = ps->inv_lin12[ax2 >> 3];
        out_b32[k] = ps->inv_lin12[bx2 >> 3];
    }
}

static inline void player_decode_rdc5_half32_lin12(
    const PlayerSession *ps,
    const uint8_t in32[32],
    int swap_ab,
    uint16_t out_a32[32],
    uint16_t out_b32[32])
{
    int32_t g12[32];
    for (int s = 0; s < 4; ++s) {
        uint16_t hdr  = (uint16_t)in32[s * 2 + 0] | ((uint16_t)in32[s * 2 + 1] << 8);
        int32_t  gmin = (int32_t)(hdr & 0xFFFU);
        int32_t  step = kRdc5GStep7Tbl[(hdr >> 12) & 0xFU];
        uint32_t pk24 = (uint32_t)in32[8 + s * 3 + 0] |
                        ((uint32_t)in32[8 + s * 3 + 1] << 8) |
                        ((uint32_t)in32[8 + s * 3 + 2] << 16);
        for (int j = 0; j < 8; ++j) {
            int32_t v = gmin + (int32_t)((pk24 >> (j * 3)) & 7U) * step;
            if (v < 0) v = 0; else if (v > 4095) v = 4095;
            g12[s * 8 + j] = v;
        }
    }
    for (int h = 0; h < 2; ++h) {
        uint16_t chdr = (uint16_t)in32[20 + h * 2 + 0] | ((uint16_t)in32[20 + h * 2 + 1] << 8);
        uint16_t rawc = chdr & 0xFFFU;
        int32_t  cmin = (rawc & 0x800U) ? ((int32_t)rawc - 4096) : (int32_t)rawc;
        int32_t  cstp = kRdc5CStep3Tbl[(chdr >> 12) & 0xFU];
        uint32_t pk32 = get_u32_le(in32 + 24 + h * 4);
        for (int j = 0; j < 16; ++j) {
            int k = h * 16 + j;
            int32_t ga = (!swap_ab)
                ? ((k > 0)  ? ((g12[k - 1] + g12[k]) >> 1) : g12[0])
                : ((k < 31) ? ((g12[k] + g12[k + 1]) >> 1) : g12[31]);
            int32_t a12 = ga + cmin + (int32_t)((pk32 >> (j * 2)) & 3U) * cstp;
            if (a12 < 0) a12 = 0; else if (a12 > 4095) a12 = 4095;
            out_a32[k] = ps->inv_lin12[a12];
            out_b32[k] = ps->inv_lin12[g12[k]];
        }
    }
}

static inline void player_decode_rdc6_half64_lin12(
    const PlayerSession *ps,
    const uint8_t half[64],
    uint16_t out_a32[32],
    uint16_t out_b32[32])
{
    static const int32_t kScale14X2[16] = {
        2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384
    };
    static const uint8_t kIdxB[31] = {
        4, 15, 14, 13, 12, 23, 22, 21, 20, 31, 30, 29, 28, 39, 38, 37,
        36, 47, 46, 45, 44, 55, 54, 53, 52, 63, 62, 61, 60, 59, 58
    };
    static const uint8_t kIdxA[26] = {
        11, 10, 9, 8, 19, 18, 17, 16, 27, 26, 25, 24, 35, 34, 33, 32,
        43, 42, 41, 40, 51, 50, 49, 48, 57, 56
    };

    uint64_t w0 = get_u64_le(half);
    uint32_t b_step   = (uint32_t)((w0 >> 59) & 0xFU);
    int32_t  b_b14_x2 = (int32_t)(((w0 >> 45) & 0x3FFFU) << 1);
    uint32_t b_imin   = (uint32_t)((w0 >> 40) & 31U);
    int32_t  b_scale  = kScale14X2[b_step];

    uint8_t vb32[32];
    for (int i = 0; i < 31; ++i) vb32[i] = half[kIdxB[i]];
    vb32[31] = 0U;

    uint32_t a_step   = (uint32_t)((w0 >> 28) & 0xFU);
    int32_t  a_b14_x2 = (int32_t)(((w0 >> 14) & 0x3FFFU) << 1);
    uint32_t a_imin   = (uint32_t)((w0 >> 9) & 31U);
    int32_t  a_scale  = kScale14X2[a_step];

    uint8_t buf29[29];
    buf29[0] = (uint8_t)(half[1] & 1U);
    buf29[1] = half[0];
    for (int i = 0; i < 26; ++i) buf29[2 + i] = half[kIdxA[i]];
    buf29[28] = 0U;

    uint8_t va32[32];
    for (int g = 0; g < 4; ++g) {
        const uint8_t *gp = buf29 + g * 7;
        uint8_t *vp = va32 + g * 8;
        vp[0] = (uint8_t)(((gp[0] << 6) | (gp[1] >> 2)) & 0x7FU);
        vp[1] = (uint8_t)(((gp[1] << 5) | (gp[2] >> 3)) & 0x7FU);
        vp[2] = (uint8_t)(((gp[2] << 4) | (gp[3] >> 4)) & 0x7FU);
        vp[3] = (uint8_t)(((gp[3] << 3) | (gp[4] >> 5)) & 0x7FU);
        vp[4] = (uint8_t)(((gp[4] << 2) | (gp[5] >> 6)) & 0x7FU);
        vp[5] = (uint8_t)(((gp[5] << 1) | (gp[6] >> 7)) & 0x7FU);
        vp[6] = (uint8_t)(gp[6] & 0x7FU);
        vp[7] = (uint8_t)((gp[7] >> 1) & 0x7FU);
    }
    va32[31] = 0U;

    const uint8_t *ga = ps->imin_gather[a_imin];
    const uint8_t *gb = ps->imin_gather[b_imin];
    for (int k = 0; k < 32; ++k) {
        int32_t ax2 = a_b14_x2 + (int32_t)va32[ga[k]] * a_scale;
        int32_t bx2 = b_b14_x2 + (int32_t)vb32[gb[k]] * b_scale;
        if (ax2 < 0) ax2 = 0; else if (ax2 > 32768) ax2 = 32768;
        if (bx2 < 0) bx2 = 0; else if (bx2 > 32768) bx2 = 32768;
        out_a32[k] = ps->inv_lin12[ax2 >> 3];
        out_b32[k] = ps->inv_lin12[bx2 >> 3];
    }
}

static uint32_t player_decode_rdc7_half(const PlayerSession *ps, const uint8_t *in, uint32_t avail, PlayerRdc7Half &u) {
    static const int32_t kScale14X2[16] = {
        2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384
    };
    if (avail < 5U) {
        sraw_zero(&u, sizeof(u));
        return avail;
    }
    uint8_t mb = in[0];
    uint32_t b_mode  = mb & 7U;
    uint32_t b_sh_hi = (mb >> 3) & 1U;
    uint32_t c_mode  = (mb >> 4) & 3U;
    uint32_t pos = 1U;
    u.b_mode = (uint8_t)b_mode;
    u.c_mode = (uint8_t)c_mode;

    if (b_mode == 0U) {
        if (pos + 2U > avail) { sraw_zero(&u, sizeof(u)); return avail; }
        uint16_t bm = (uint16_t)in[pos] | ((uint16_t)in[pos + 1U] << 8);
        pos += 2U;
        int32_t b_x2 = (int32_t)bm << 1;
        if (b_x2 > 32768) b_x2 = 32768;
        for (int k = 0; k < 32; ++k) u.g_lo[k] = u.g_mid[k] = u.g_hi[k] = b_x2;
    } else if (b_mode <= 4U) {
        uint32_t need = 3U + ((b_mode == 1U) ? 4U : ((b_mode == 2U) ? 8U : ((b_mode == 3U) ? 12U : 16U)));
        if (pos + need > avail) { sraw_zero(&u, sizeof(u)); return avail; }
        uint32_t bh = (uint32_t)in[pos] | ((uint32_t)in[pos + 1U] << 8) | ((uint32_t)in[pos + 2U] << 16);
        pos += 3U;
        uint32_t b_imin   = bh & 31U;
        int32_t  b_x2     = (int32_t)(((bh >> 5) & 0x3FFFU) << 1);
        uint32_t b_step   = (bh >> 19) & 0xFU;
        uint32_t b_sub_sh = ((bh >> 23) & 1U) | (b_sh_hi << 1);
        int32_t  b_sc     = kScale14X2[b_step];

        uint8_t vb_lo[32], vb_mid[32], vb_hi[32];
        sraw_zero(vb_lo, 32); sraw_zero(vb_mid, 32); sraw_zero(vb_hi, 32);
        if (b_mode == 1U) {
            uint32_t pk = get_u32_le(in + pos); pos += 4U;
            for (int i = 0; i < 31; ++i) {
                uint32_t q = (pk >> i) & 1U;
                vb_lo[i]  = (uint8_t)((q * 128U) >> b_sub_sh);
                vb_mid[i] = (uint8_t)((q * 128U + 64U) >> b_sub_sh);
                vb_hi[i]  = (uint8_t)((q * 128U + 127U) >> b_sub_sh);
            }
        } else if (b_mode == 2U) {
            uint64_t pk = get_u64_le(in + pos); pos += 8U;
            for (int i = 0; i < 31; ++i) {
                uint32_t q = (uint32_t)((pk >> (i * 2)) & 3ULL);
                vb_lo[i]  = (uint8_t)((q * 64U) >> b_sub_sh);
                vb_mid[i] = (uint8_t)((q * 64U + 32U) >> b_sub_sh);
                vb_hi[i]  = (uint8_t)((q * 64U + 63U) >> b_sub_sh);
            }
        } else if (b_mode == 3U) {
            for (int g = 0; g < 4; ++g) {
                uint32_t pk = (uint32_t)in[pos] | ((uint32_t)in[pos + 1U] << 8) | ((uint32_t)in[pos + 2U] << 16);
                pos += 3U;
                for (int j = 0; j < 8; ++j) {
                    int idx = g * 8 + j;
                    if (idx < 31) {
                        uint32_t q = (pk >> (j * 3)) & 7U;
                        vb_lo[idx]  = (uint8_t)((q * 32U) >> b_sub_sh);
                        vb_mid[idx] = (uint8_t)((q * 32U + 16U) >> b_sub_sh);
                        vb_hi[idx]  = (uint8_t)((q * 32U + 31U) >> b_sub_sh);
                    }
                }
            }
        } else {
            for (int i = 0; i < 16; ++i) {
                uint8_t b = in[pos++];
                uint32_t q0 = b & 0xFU, q1 = b >> 4;
                vb_lo[i * 2]  = (uint8_t)((q0 * 16U) >> b_sub_sh);
                vb_mid[i * 2] = (uint8_t)((q0 * 16U + 8U) >> b_sub_sh);
                vb_hi[i * 2]  = (uint8_t)((q0 * 16U + 15U) >> b_sub_sh);
                if (i * 2 + 1 < 31) {
                    vb_lo[i * 2 + 1]  = (uint8_t)((q1 * 16U) >> b_sub_sh);
                    vb_mid[i * 2 + 1] = (uint8_t)((q1 * 16U + 8U) >> b_sub_sh);
                    vb_hi[i * 2 + 1]  = (uint8_t)((q1 * 16U + 15U) >> b_sub_sh);
                }
            }
        }
        const uint8_t *gb = ps->imin_gather[b_imin];
        for (int k = 0; k < 32; ++k) {
            uint8_t bi = gb[k];
            if (bi == 31U) {
                int32_t v = b_x2 < 0 ? 0 : (b_x2 > 32768 ? 32768 : b_x2);
                u.g_lo[k] = u.g_mid[k] = u.g_hi[k] = v;
            } else {
                int32_t vlo = b_x2 + (int32_t)vb_lo[bi] * b_sc;
                int32_t vmd = b_x2 + (int32_t)vb_mid[bi] * b_sc;
                int32_t vhi = b_x2 + (int32_t)vb_hi[bi] * b_sc;
                u.g_lo[k]  = vlo < 0 ? 0 : (vlo > 32768 ? 32768 : vlo);
                u.g_mid[k] = vmd < 0 ? 0 : (vmd > 32768 ? 32768 : vmd);
                u.g_hi[k]  = vhi < 0 ? 0 : (vhi > 32768 ? 32768 : vhi);
            }
        }
    } else {
        if (pos + 20U > avail) { sraw_zero(&u, sizeof(u)); return avail; }
        uint64_t ghdr = get_u64_le(in + pos);
        const uint8_t *gp = in + pos + 8U;
        pos += 20U;
        for (int s = 0; s < 4; ++s) {
            uint32_t sh = (uint32_t)((ghdr >> (s * 16)) & 0xFFFFU);
            int32_t gmin = (int32_t)(sh & 0xFFFU);
            int32_t gst  = kRdc5GStep7Tbl[(sh >> 12) & 0xFU];
            uint32_t pk = (uint32_t)gp[s * 3] | ((uint32_t)gp[s * 3 + 1] << 8) | ((uint32_t)gp[s * 3 + 2] << 16);
            for (int j = 0; j < 8; ++j) {
                int32_t b12 = gmin + (int32_t)((pk >> (j * 3)) & 7U) * gst;
                if (b12 > 4095) b12 = 4095;
                u.g_lo[s * 8 + j] = u.g_mid[s * 8 + j] = u.g_hi[s * 8 + j] = b12 << 3;
            }
        }
    }

    if (c_mode == 0U) {
        if (pos + 2U > avail) return avail;
        int16_t mdc = (int16_t)((uint16_t)in[pos] | ((uint16_t)in[pos + 1U] << 8));
        pos += 2U;
        for (int k = 0; k < 32; ++k) u.dc_b12[k] = (int32_t)mdc;
    } else if (c_mode == 1U) {
        if (pos + 3U > avail) return avail;
        uint32_t pk24 = (uint32_t)in[pos] | ((uint32_t)in[pos + 1U] << 8) | ((uint32_t)in[pos + 2U] << 16);
        pos += 3U;
        int32_t mL = (int32_t)(pk24 & 0xFFFU); if (mL & 0x800) mL -= 4096;
        int32_t mR = (int32_t)((pk24 >> 12) & 0xFFFU); if (mR & 0x800) mR -= 4096;
        for (int k = 0; k < 32; ++k) {
            int32_t num = (2 * k - 15) * (mR - mL);
            int32_t dc = mL + ((num >= 0) ? ((num + 16) / 32) : ((num - 16) / 32));
            if (dc < -2048) dc = -2048; else if (dc > 2047) dc = 2047;
            u.dc_b12[k] = dc;
        }
    } else if (c_mode == 2U) {
        if (pos + 6U > avail) return avail;
        uint16_t chdr = (uint16_t)in[pos] | ((uint16_t)in[pos + 1U] << 8);
        uint32_t pk32 = get_u32_le(in + pos + 2U);
        pos += 6U;
        int32_t cmin = (int32_t)(chdr & 0xFFFU); if (cmin & 0x800) cmin -= 4096;
        int32_t cst  = kRdc7CStep1Tbl[(chdr >> 12) & 0xFU];
        for (int k = 0; k < 32; ++k) u.dc_b12[k] = cmin + (int32_t)((pk32 >> k) & 1U) * cst;
    } else {
        if (pos + 12U > avail) return avail;
        uint32_t chdr = get_u32_le(in + pos);
        uint32_t cp0  = get_u32_le(in + pos + 4U);
        uint32_t cp1  = get_u32_le(in + pos + 8U);
        pos += 12U;
        for (int s = 0; s < 2; ++s) {
            uint32_t sh = (chdr >> (s * 16)) & 0xFFFFU;
            int32_t cmin = (int32_t)(sh & 0xFFFU); if (cmin & 0x800) cmin -= 4096;
            int32_t cst  = kRdc5CStep3Tbl[(sh >> 12) & 0xFU];
            uint32_t pk  = (s == 0) ? cp0 : cp1;
            for (int j = 0; j < 16; ++j) u.dc_b12[s * 16 + j] = cmin + (int32_t)((pk >> (j * 2)) & 3U) * cst;
        }
    }
    return pos;
}

static void player_decode_rdc7_row_lin12(PlayerSession *ps, uint32_t sy_half) {
    uint32_t cols_tile = ps->width / 64U;
    if (cols_tile == 0U || cols_tile > 128U) return;
    const uint8_t *fb = ps->frame_buf;
    if (fb[0] != 'R' || fb[1] != 'D' || fb[2] != 'C' || fb[3] != '7' || fb[4] != 1U) return;
    uint32_t rows_half = (uint32_t)fb[6] | ((uint32_t)fb[7] << 8);
    uint32_t total_len = get_u32_le(fb + 12);
    if (sy_half >= rows_half || total_len > ps->frame_buf_cap) return;
    uint32_t off0 = get_u32_le(fb + 16U + sy_half * 4U);
    uint32_t off1 = get_u32_le(fb + 16U + (sy_half + 1U) * 4U);
    if (off0 >= off1 || off1 > total_len) return;

    const uint8_t *row_in = fb + off0;
    uint32_t row_len = off1 - off0;
    uint32_t p = 0U;
    for (uint32_t ct = 0U; ct < cols_tile; ++ct) {
        p += player_decode_rdc7_half(ps, row_in + p, (p < row_len) ? (row_len - p) : 0U, ps->rdc7_h0[ct]);
        p += player_decode_rdc7_half(ps, row_in + p, (p < row_len) ? (row_len - p) : 0U, ps->rdc7_h1[ct]);
        int32_t gr0[32], gb0[32];
        for (int k = 0; k < 32; ++k) { gr0[k] = ps->rdc7_h0[ct].g_mid[k]; gb0[k] = ps->rdc7_h1[ct].g_mid[k]; }
        for (int k = 0; k < 32; ++k) {
            int32_t hb0 = (ps->rdc7_h0[ct].g_hi[k] - ps->rdc7_h0[ct].g_lo[k]) >> 1;
            if (ps->rdc7_h0[ct].b_mode >= 1U && ps->rdc7_h0[ct].b_mode <= 2U && hb0 >= 8) {
                int32_t vp = (gb0[k] + gb0[k < 31 ? (k + 1) : 31] + 1) >> 1;
                int32_t hp = (gr0[k > 0 ? (k - 1) : 0] + 2 * gr0[k] + gr0[k < 31 ? (k + 1) : 31] + 2) >> 2;
                int32_t diff = vp - gr0[k]; if (diff < 0) diff = -diff;
                int32_t tgt = (diff <= hb0 + 120) ? ((vp + hp + 1) >> 1) : hp;
                if (tgt < ps->rdc7_h0[ct].g_lo[k]) tgt = ps->rdc7_h0[ct].g_lo[k];
                if (tgt > ps->rdc7_h0[ct].g_hi[k]) tgt = ps->rdc7_h0[ct].g_hi[k];
                ps->rdc7_h0[ct].g_mid[k] = tgt;
            }
            int32_t hb1 = (ps->rdc7_h1[ct].g_hi[k] - ps->rdc7_h1[ct].g_lo[k]) >> 1;
            if (ps->rdc7_h1[ct].b_mode >= 1U && ps->rdc7_h1[ct].b_mode <= 2U && hb1 >= 8) {
                int32_t vp = (gr0[k > 0 ? (k - 1) : 0] + gr0[k] + 1) >> 1;
                int32_t hp = (gb0[k > 0 ? (k - 1) : 0] + 2 * gb0[k] + gb0[k < 31 ? (k + 1) : 31] + 2) >> 2;
                int32_t diff = vp - gb0[k]; if (diff < 0) diff = -diff;
                int32_t tgt = (diff <= hb1 + 120) ? ((vp + hp + 1) >> 1) : hp;
                if (tgt < ps->rdc7_h1[ct].g_lo[k]) tgt = ps->rdc7_h1[ct].g_lo[k];
                if (tgt > ps->rdc7_h1[ct].g_hi[k]) tgt = ps->rdc7_h1[ct].g_hi[k];
                ps->rdc7_h1[ct].g_mid[k] = tgt;
            }
        }
    }

    auto emit_half = [&](PlayerRdc7Half *hv, int swap_ab, uint16_t *out_a, uint16_t *out_b) {
        for (uint32_t ct = 0U; ct < cols_tile; ++ct) {
            PlayerRdc7Half &u = hv[ct];
            if (u.b_mode == 0U) {
                int32_t g_cur = u.g_mid[0];
                int32_t g_L = (ct > 0U) ? hv[ct - 1U].g_mid[31] : g_cur;
                int32_t g_R = (ct + 1U < cols_tile) ? hv[ct + 1U].g_mid[0] : g_cur;
                int32_t dL = g_L - g_cur; if (dL < 0) dL = -dL;
                int32_t dR = g_R - g_cur; if (dR < 0) dR = -dR;
                int smL = (ct > 0U && dL <= 320) ? 1 : 0;
                int smR = (ct + 1U < cols_tile && dR <= 320) ? 1 : 0;
                if (smL || smR) {
                    int32_t eL = smL ? ((g_L + g_cur + 1) >> 1) : g_cur;
                    int32_t eR = smR ? ((g_R + g_cur + 1) >> 1) : g_cur;
                    for (int k = 0; k < 16; ++k) {
                        int32_t v = eL + (((g_cur - eL) * (2 * k + 1) + 16) >> 5);
                        u.g_mid[k] = v < 0 ? 0 : (v > 32768 ? 32768 : v);
                    }
                    for (int k = 16; k < 32; ++k) {
                        int32_t v = g_cur + (((eR - g_cur) * (2 * (k - 16) + 1) + 16) >> 5);
                        u.g_mid[k] = v < 0 ? 0 : (v > 32768 ? 32768 : v);
                    }
                }
            }
        }
        for (uint32_t ct = 0U; ct < cols_tile; ++ct) {
            const PlayerRdc7Half &u = hv[ct];
            int32_t dc_cur = u.dc_b12[0];
            int32_t dL = (ct > 0U) ? (hv[ct - 1U].dc_b12[31] - dc_cur) : 9999; if (dL < 0) dL = -dL;
            int32_t dR = (ct + 1U < cols_tile) ? (hv[ct + 1U].dc_b12[0] - dc_cur) : 9999; if (dR < 0) dR = -dR;
            int smL = (u.c_mode == 0U && ct > 0U && dL <= 48) ? 1 : 0;
            int smR = (u.c_mode == 0U && ct + 1U < cols_tile && dR <= 48) ? 1 : 0;
            int32_t eL = smL ? ((hv[ct - 1U].dc_b12[31] + dc_cur) >> 1) : dc_cur;
            int32_t eR = smR ? ((hv[ct + 1U].dc_b12[0]  + dc_cur) >> 1) : dc_cur;
            for (int k = 0; k < 32; ++k) {
                int32_t gx2 = u.g_mid[k];
                int32_t ga_x2 = (!swap_ab)
                    ? (((k > 0 ? u.g_mid[k - 1] : (ct > 0U ? hv[ct - 1U].g_mid[31] : gx2)) + gx2 + 1) >> 1)
                    : ((gx2 + (k < 31 ? u.g_mid[k + 1] : (ct + 1U < cols_tile ? hv[ct + 1U].g_mid[0] : gx2)) + 1) >> 1);
                int32_t dc = u.dc_b12[k];
                if (u.c_mode == 0U && (smL || smR)) {
                    dc = (k < 16) ? (eL + (((dc_cur - eL) * (2 * k + 1)) >> 5))
                                  : (dc_cur + (((eR - dc_cur) * (2 * (k - 16) + 1)) >> 5));
                }
                int32_t ax2 = ga_x2 + dc * 8;
                if (ax2 < 0) ax2 = 0; else if (ax2 > 32768) ax2 = 32768;
                out_a[ct * 32U + (uint32_t)k] = ps->inv_lin12[ax2 >> 3];
                out_b[ct * 32U + (uint32_t)k] = ps->inv_lin12[gx2 >> 3];
            }
        }
    };
    emit_half(ps->rdc7_h0, 0, ps->rdc7_r, ps->rdc7_gr);
    emit_half(ps->rdc7_h1, 1, ps->rdc7_b, ps->rdc7_gb);
}

static void player_format_tc(uint32_t tc_packed, uint32_t fps_num, uint32_t fps_den, uint32_t frame_idx, char out[16]) {
    uint32_t nom_fps = (fps_num + (fps_den >> 1)) / (fps_den ? fps_den : 1U);
    if (nom_fps == 0U) nom_fps = 25U;
    if (nom_fps >= 100U) nom_fps >>= 1;
    auto bcd = [](uint32_t b) -> uint32_t { return ((b >> 4) & 0xFU) * 10U + (b & 0xFU); };
    uint32_t hh = bcd((tc_packed >> 24) & 0x3FU);
    uint32_t mm = bcd((tc_packed >> 16) & 0x7FU);
    uint32_t ss = bcd((tc_packed >> 8)  & 0x7FU);
    uint32_t ff = bcd(tc_packed & 0x3FU);
    uint64_t tot = (((uint64_t)hh * 60ULL + mm) * 60ULL + ss) * nom_fps + ff + frame_idx;
    uint32_t o_ff = (uint32_t)(tot % nom_fps); tot /= nom_fps;
    uint32_t o_ss = (uint32_t)(tot % 60ULL);   tot /= 60ULL;
    uint32_t o_mm = (uint32_t)(tot % 60ULL);   tot /= 60ULL;
    uint32_t o_hh = (uint32_t)(tot % 24ULL);
    StrBuf sb;
    sb_init(sb, out, 16);
    sb_u32_pad(sb, o_hh, 2); sb_ch(sb, ':');
    sb_u32_pad(sb, o_mm, 2); sb_ch(sb, ':');
    sb_u32_pad(sb, o_ss, 2); sb_ch(sb, ':');
    sb_u32_pad(sb, o_ff, 2);
}

static void player_render_frame_and_hud(
    PlayerSession *ps,
    uint32_t frame_idx,
    uint32_t view_mode,
    int is_playing,
    uint32_t frame_iso,
    uint32_t frame_sh_num,
    uint32_t frame_sh_den,
    uint32_t frame_sh_ang,
    uint32_t frame_wb)
{
    int is_3x2 = (ps->active_h * 16U > ps->active_w * 10U) ? 1 : 0; // > 16:10 -> 3:2 (640x428), else 16:9 (640x360)
    int vid_y0 = is_3x2 ? 26 : 60;
    int vid_h  = is_3x2 ? 428 : 360;

    // Fill opaque black bars above & below active video viewport
    uint16_t blk_bar = exposure_assist::rgba4444(0, 0, 0, 15);
    exposure_assist::fill_rect(ps->fb, 0, 0, 640, vid_y0, blk_bar);
    exposure_assist::fill_rect(ps->fb, 0, vid_y0 + vid_h, 640, 480 - (vid_y0 + vid_h), blk_bar);

    // Color pipeline setup (Rec.709 vs S-Log3)
    int use_slog3_curve = (view_mode == 1U) ? 1 : 0;
    const uint8_t *tone_lut = use_slog3_curve ? ps->tone_slog3_u8 : ps->tone_709_u8;

    int32_t rg_q10 = 1024, gg_q10 = 1024, bg_q10 = 1024;
    if ((ps->color_hint & 1U) == 0U) {
        float t = (float)frame_wb;
        if (t < 2000.0f) t = 2000.0f;
        if (t > 12000.0f) t = 12000.0f;
        float lr = sraw_fast_lnf(t * (1.0f / 5500.0f));
        rg_q10 = (int32_t)(2.18f * sraw_fast_expf(0.52f * lr) * 1024.0f + 0.5f);
        bg_q10 = (int32_t)(1.58f * sraw_fast_expf(-0.62f * lr) * 1024.0f + 0.5f);
    }

    int32_t m00, m01, m02, m10, m11, m12, m20, m21, m22;
    if (use_slog3_curve) {
        m00 =  1275; m01 = -200; m02 =  -51;
        m10 =  -108; m11 = 1316; m12 = -184;
        m20 =    15; m21 = -271; m22 = 1280;
    } else {
        m00 =  1759; m01 = -575; m02 = -159;
        m10 =  -190; m11 = 1649; m12 = -434;
        m20 =     1; m21 = -471; m22 = 1494;
    }

    uint32_t cols_tile = ps->width / 64U;
    uint32_t act_pairs_x = ps->active_w >> 1;
    uint32_t act_pairs_y = ps->active_h >> 1;
    static const uint8_t kDither2x2[4] = { 0U, 8U, 12U, 4U };

    uint16_t r32[32], gr32[32], gb32[32], b32[32];
    uint32_t cur_rdc7_sy = 0xffffffffU;

    for (int dy = 0; dy < vid_h; ++dy) {
        uint32_t sy_half = ((uint32_t)dy * act_pairs_y) / (uint32_t)vid_h;
        if (sy_half >= (ps->height >> 1)) sy_half = (ps->height >> 1) - 1U;
        if (ps->raw_fmt == 7U && sy_half != cur_rdc7_sy) {
            cur_rdc7_sy = sy_half;
            player_decode_rdc7_row_lin12(ps, sy_half);
        }

        uint32_t cur_ct = 0xffffffffU;
        uint16_t *drow = ps->fb + (vid_y0 + dy) * 640;
        uint8_t  *yrow = ps->y_buf + dy * 640;
        const uint8_t *dith_row = kDither2x2 + ((dy & 1) << 1);

        for (int dx = 0; dx < 640; ++dx) {
            uint32_t sx_pair = ((uint32_t)dx * act_pairs_x) / 640U;
            uint32_t ct = sx_pair >> 5;
            uint32_t k  = sx_pair & 31U;

            int32_t rl, gl, bl;
            if (ps->raw_fmt == 7U) {
                rl = ((int32_t)ps->rdc7_r[sx_pair] * rg_q10) >> 10;
                gl = (((int32_t)ps->rdc7_gr[sx_pair] + (int32_t)ps->rdc7_gb[sx_pair]) * gg_q10) >> 11;
                bl = ((int32_t)ps->rdc7_b[sx_pair] * bg_q10) >> 10;
            } else {
                if (ct != cur_ct) {
                    cur_ct = ct;
                    if (ps->raw_fmt == 4U) {
                        const uint8_t *t60 = ps->frame_buf + ((uint64_t)sy_half * cols_tile + ct) * 60ULL;
                        player_decode_rdc4_half30_lin12(ps, t60 + 0,  r32,  gr32);
                        player_decode_rdc4_half30_lin12(ps, t60 + 30, b32,  gb32);
                    } else if (ps->raw_fmt == 5U) {
                        const uint8_t *t64 = ps->frame_buf + ((uint64_t)sy_half * cols_tile + ct) * 64ULL;
                        player_decode_rdc5_half32_lin12(ps, t64 + 0,  0, r32, gr32);
                        player_decode_rdc5_half32_lin12(ps, t64 + 32, 1, b32, gb32);
                    } else if (ps->raw_fmt == 6U) {
                        const uint8_t *t128 = ps->frame_buf + ((uint64_t)sy_half * cols_tile + ct) * 128ULL;
                        uint8_t h0[64], h1[64];
                        for (int blk = 0; blk < 8; ++blk) {
                            sraw_copy(h0 + blk * 8, t128 + blk * 16 + 0, 8);
                            sraw_copy(h1 + blk * 8, t128 + blk * 16 + 8, 8);
                        }
                        player_decode_rdc6_half64_lin12(ps, h0, r32, gr32);
                        player_decode_rdc6_half64_lin12(ps, h1, b32, gb32);
                    } else {
                        const uint8_t *sp = ps->frame_buf + ((uint64_t)sy_half * (ps->width >> 1) + (ct << 5)) * 8ULL;
                        uint32_t blk = (ps->black_level < 16384U) ? ps->black_level : 512U;
                        uint32_t rng = ((ps->white_level > blk + 1024U) ? ps->white_level : 65535U) - blk;
                        for (int j = 0; j < 32; ++j) {
                            uint32_t p0 = (uint32_t)sp[0] | ((uint32_t)sp[1] << 8);
                            uint32_t p1 = (uint32_t)sp[2] | ((uint32_t)sp[3] << 8);
                            uint32_t p2 = (uint32_t)sp[4] | ((uint32_t)sp[5] << 8);
                            uint32_t p3 = (uint32_t)sp[6] | ((uint32_t)sp[7] << 8);
                            r32[j]  = (uint16_t)((p0 > blk) ? (((p0 - blk) * 4095U) / rng) : 0U);
                            gr32[j] = (uint16_t)((p1 > blk) ? (((p1 - blk) * 4095U) / rng) : 0U);
                            gb32[j] = (uint16_t)((p2 > blk) ? (((p2 - blk) * 4095U) / rng) : 0U);
                            b32[j]  = (uint16_t)((p3 > blk) ? (((p3 - blk) * 4095U) / rng) : 0U);
                            sp += 8;
                        }
                    }
                }

                rl = ((int32_t)r32[k] * rg_q10) >> 10;
                gl = (((int32_t)gr32[k] + (int32_t)gb32[k]) * gg_q10) >> 11;
                bl = ((int32_t)b32[k] * bg_q10) >> 10;
            }

            int32_t rc = (m00 * rl + m01 * gl + m02 * bl) >> 10;
            int32_t gc = (m10 * rl + m11 * gl + m12 * bl) >> 10;
            int32_t bc = (m20 * rl + m21 * gl + m22 * bl) >> 10;
            if (rc < 0) rc = 0; else if (rc > 4095) rc = 4095;
            if (gc < 0) gc = 0; else if (gc > 4095) gc = 4095;
            if (bc < 0) bc = 0; else if (bc > 4095) bc = 4095;

            uint32_t r8 = tone_lut[rc];
            uint32_t g8 = tone_lut[gc];
            uint32_t b8 = tone_lut[bc];

            yrow[dx] = (uint8_t)((54U * r8 + 183U * g8 + 19U * b8) >> 8);

            uint32_t d = dith_row[dx & 1];
            uint32_t r4 = (r8 + d > 255U) ? 15U : ((r8 + d) >> 4);
            uint32_t g4 = (g8 + d > 255U) ? 15U : ((g8 + d) >> 4);
            uint32_t b4 = (b8 + d > 255U) ? 15U : ((b8 + d) >> 4);
            drow[dx] = exposure_assist::rgba4444((uint8_t)r4, (uint8_t)g4, (uint8_t)b4, 15U);
        }
    }

    // Apply ARRI False Color (view_mode == 2) or Luma Waveform over Rec.709 (view_mode == 3)
    if (view_mode == 2U || view_mode == 3U) {
        exposure_assist::RenderConfig rcfg;
        rcfg.mode           = (view_mode == 2U) ? exposure_assist::ASSIST_FALSE_COLOR : exposure_assist::ASSIST_WAVEFORM;
        rcfg.slog3          = 0;
        rcfg.open_gate      = is_3x2;
        rcfg.toast          = 0;
        rcfg.sraw_hud       = 0;
        rcfg.sraw_rec_active = 0;
        rcfg.sraw_blink_on  = 0;
        rcfg.preserve_bg    = 1;
        rcfg.prev_y0        = 0;
        rcfg.prev_y1        = 0;
        rcfg.out_y0         = 480;
        rcfg.out_y1         = 0;
        exposure_assist::render_assist_overlay(ps->fb, ps->hist_buf, ps->y_buf, 640, vid_h, 640, rcfg);
    }

    // ---------- Top Cinema Line Player Header Bar (y = 0..25) ----------
    uint16_t bar_bg  = exposure_assist::rgba4444(1, 1, 1, 15);
    uint16_t bar_sep = exposure_assist::rgba4444(6, 6, 6, 15);
    exposure_assist::fill_rect(ps->fb, 0, 0, 640, 25, bar_bg);
    exposure_assist::fill_rect(ps->fb, 0, 25, 640, 1, bar_sep);

    uint16_t pill_col = is_playing ? exposure_assist::rgba4444(1, 11, 3, 15)
                                   : exposure_assist::rgba4444(14, 9, 1, 15);
    exposure_assist::fill_rect(ps->fb, 6, 4, 46, 17, pill_col);
    exposure_assist::draw_text(ps->fb, 11, 9, is_playing ? ">PLAY" : "PAUSE", exposure_assist::rgba4444(15, 15, 15, 15), 1);

    char top_info[96];
    StrBuf tsb;
    sb_init(tsb, top_info, sizeof(top_info));
    sb_str(tsb, ps->clips[ps->cur_clip_idx].name);
    sb_str(tsb, " (");
    sb_u64(tsb, (uint64_t)(ps->cur_clip_idx + 1));
    sb_ch(tsb, '/');
    sb_u64(tsb, ps->clip_count);
    sb_str(tsb, ") ");
    sb_str(tsb, is_lt_raw_fmt(ps->raw_fmt) ? "LT " : (ps->raw_fmt == 6U) ? "HQ " : "16B ");
    sb_u64(tsb, ps->active_w);
    sb_ch(tsb, 'X');
    sb_u64(tsb, ps->active_h);
    sb_ch(tsb, ' ');
    sb_u64(tsb, (ps->fps_num + (ps->fps_den >> 1)) / (ps->fps_den ? ps->fps_den : 1U));
    sb_str(tsb, "P ISO");
    sb_u64(tsb, frame_iso);
    sb_ch(tsb, ' ');
    if (frame_sh_ang >= 1000U) {
        sb_u64(tsb, frame_sh_ang / 1000U);
        sb_str(tsb, "DEG ");
    } else {
        sb_u64(tsb, frame_sh_num);
        sb_ch(tsb, '/');
        sb_u64(tsb, frame_sh_den);
        sb_ch(tsb, ' ');
    }
    sb_u64(tsb, frame_wb);
    sb_ch(tsb, 'K');
    if (ps->color_hint & 4U) sb_str(tsb, " LOG3");
    exposure_assist::draw_text(ps->fb, 58, 9, top_info, exposure_assist::rgba4444(14, 14, 14, 15), 1);

    static const char *const kViewBadges[4] = { "709", "SLOG3", "FALSEC", "709+WF" };
    const char *vb = kViewBadges[view_mode & 3U];
    int vblen = (int)sraw_strlen(vb);
    int vbw = vblen * 6 + 10;
    int vbx = 634 - vbw;
    exposure_assist::fill_rect(ps->fb, vbx, 4, vbw, 17, exposure_assist::rgba4444(3, 5, 10, 15));
    exposure_assist::draw_border(ps->fb, vbx, 4, vbw, 17, exposure_assist::rgba4444(7, 11, 15, 15));
    exposure_assist::draw_text(ps->fb, vbx + 5, 9, vb, exposure_assist::rgba4444(15, 15, 15, 15), 1);

    // ---------- Bottom Cinema Transport & Scrubber Bar (y = 454..479) ----------
    exposure_assist::fill_rect(ps->fb, 0, 454, 640, 26, bar_bg);
    exposure_assist::fill_rect(ps->fb, 0, 454, 640, 1, bar_sep);

    // Progress scrubber track (x = 10..629, w = 620, y = 457..460)
    exposure_assist::fill_rect(ps->fb, 10, 457, 620, 4, exposure_assist::rgba4444(4, 4, 4, 15));
    int prog_w = (ps->total_frames > 1U)
                     ? (int)(((uint64_t)(frame_idx + 1U) * 620ULL) / (uint64_t)ps->total_frames)
                     : 620;
    if (prog_w < 2) prog_w = 2;
    if (prog_w > 620) prog_w = 620;
    exposure_assist::fill_rect(ps->fb, 10, 457, prog_w, 4, pill_col);

    char tc_str[16];
    player_format_tc(ps->start_tc_bcd, ps->fps_num, ps->fps_den, frame_idx, tc_str);

    char bot_left[64];
    StrBuf bsb;
    sb_init(bsb, bot_left, sizeof(bot_left));
    sb_str(bsb, "TC ");
    sb_str(bsb, tc_str);
    sb_str(bsb, "  FRM ");
    sb_u32_pad(bsb, frame_idx + 1U, 4);
    sb_ch(bsb, '/');
    sb_u32_pad(bsb, ps->total_frames, 4);
    exposure_assist::draw_text(ps->fb, 10, 466, bot_left, exposure_assist::rgba4444(15, 15, 15, 15), 1);

    exposure_assist::draw_text(ps->fb, 314, 466, "OK:PLAY  WHEEL:SCRUB  U/D:CLIP  DEL:VIEW  PB:EXIT",
                               exposure_assist::rgba4444(11, 12, 13, 15), 1);
}

static void *sraw_player_thread(void *) {
    unlock_thread_cpus(0xFULL);

    long ps_mr = g_host.sc6(222, 0, (long)((sizeof(PlayerSession) + 4095ULL) & ~4095ULL), 3, 0x22, -1, 0);
    if (ps_mr <= 0 || (uint64_t)ps_mr >= 0xfffffffffffff000ULL) {
        g_player_state = 0U;
        return 0;
    }
    PlayerSession *ps = (PlayerSession *)ps_mr;
    sraw_zero(ps, sizeof(*ps));

    ps->frame_buf_cap = 13U * 1024U * 1024U; // fits full 4288x2848 RDC6 HQ (12.21 MB) and RDC4 LT (5.72 MB)
    ps->idx_buf_cap   = (uint64_t)kSrawMaxIndexFrames * kSrawIndxEntryBytes;
    long fb_mr  = g_host.sc6(222, 0, (long)ps->frame_buf_cap, 3, 0x22, -1, 0);
    long idx_mr = g_host.sc6(222, 0, (long)ps->idx_buf_cap, 3, 0x22, -1, 0);
    if (fb_mr <= 0 || (uint64_t)fb_mr >= 0xfffffffffffff000ULL ||
        idx_mr <= 0 || (uint64_t)idx_mr >= 0xfffffffffffff000ULL) {
        if (fb_mr > 0 && (uint64_t)fb_mr < 0xfffffffffffff000ULL) g_host.sc4(215, fb_mr, (long)ps->frame_buf_cap, 0, 0);
        if (idx_mr > 0 && (uint64_t)idx_mr < 0xfffffffffffff000ULL) g_host.sc4(215, idx_mr, (long)ps->idx_buf_cap, 0, 0);
        g_host.sc4(215, ps_mr, (long)((sizeof(PlayerSession) + 4095ULL) & ~4095ULL), 0, 0);
        if (g_host.show_toast) g_host.show_toast("SRAW PLAYER: OUT OF RAM", 1800U);
        g_player_state = 0U;
        return 0;
    }
    ps->frame_buf = (uint8_t *)fb_mr;
    ps->idx_buf   = (uint8_t *)idx_mr;

    if (player_scan_clips(ps) == 0U) {
        char ebuf[96];
        StrBuf esb;
        sb_init(esb, ebuf, sizeof(ebuf));
        sb_str(esb, "PLAYER_NO_CLIPS\n");
        write_player_status_file(esb.buf, (uint32_t)esb.len);

        g_host.sc4(215, idx_mr, (long)ps->idx_buf_cap, 0, 0);
        g_host.sc4(215, fb_mr, (long)ps->frame_buf_cap, 0, 0);
        g_host.sc4(215, ps_mr, (long)((sizeof(PlayerSession) + 4095ULL) & ~4095ULL), 0, 0);
        if (g_host.show_toast) g_host.show_toast("NO .SRAW CLIPS ON CARD", 1800U);
        g_player_state = 0U;
        return 0;
    }

    player_init_static_luts(ps);

    if (player_open_clip(ps, (int32_t)ps->clip_count - 1) != 0) {
        g_host.sc4(215, idx_mr, (long)ps->idx_buf_cap, 0, 0);
        g_host.sc4(215, fb_mr, (long)ps->frame_buf_cap, 0, 0);
        g_host.sc4(215, ps_mr, (long)((sizeof(PlayerSession) + 4095ULL) & ~4095ULL), 0, 0);
        if (g_host.show_toast) g_host.show_toast("SRAW PLAYER: OPEN FAILED", 1800U);
        g_player_state = 0U;
        return 0;
    }

    g_player_state = 2U; // ACTIVE

    uint32_t cur_frame     = 0U;
    uint32_t loaded_frame  = 0xffffffffU;
    int32_t  loaded_clip   = -1;
    uint32_t last_view     = 0xffffffffU;
    int      last_playing  = -1;
    uint64_t play_anchor_ns = now_ns();
    uint32_t play_anchor_frame = 0U;

    uint32_t frame_iso    = ps->iso;
    uint32_t frame_sh_num = ps->shutter_num;
    uint32_t frame_sh_den = ps->shutter_den;
    uint32_t frame_sh_ang = ps->shutter_ang_mdeg;
    uint32_t frame_wb     = ps->wb_kelvin;

    uint64_t io_us_sum  = 0ULL;
    uint64_t dec_us_sum = 0ULL;
    uint32_t frames_rendered = 0U;

    while (!g_player_stop_req) {
        // Safety auto-exit if camera leaves Movie mode (e.g. Mode Dial or USB MSC)
        if (g_host.appfw_base && *(const volatile uint32_t *)(g_host.appfw_base + 0x7f721f8ULL) != 3U) {
            break;
        }

        // 1. Handle Up/Down clip switch requests
        int32_t cdelta = __sync_fetch_and_and(&g_player_clip_delta, 0);
        if (cdelta != 0 && ps->clip_count > 1U) {
            int32_t next_c = (ps->cur_clip_idx + cdelta) % (int32_t)ps->clip_count;
            if (next_c < 0) next_c += (int32_t)ps->clip_count;
            if (player_open_clip(ps, next_c) == 0) {
                cur_frame         = 0U;
                loaded_frame      = 0xffffffffU;
                play_anchor_ns    = now_ns();
                play_anchor_frame = 0U;
                frame_iso         = ps->iso;
                frame_sh_num      = ps->shutter_num;
                frame_sh_den      = ps->shutter_den;
                frame_sh_ang      = ps->shutter_ang_mdeg;
                frame_wb          = ps->wb_kelvin;
            }
        }

        // 2. Handle frame step / wheel scrub requests
        int32_t fdelta = __sync_fetch_and_and(&g_player_step_delta, 0);
        int is_playing = (g_player_playing != 0U) ? 1 : 0;
        if (fdelta != 0) {
            g_player_playing = 0U;
            is_playing = 0;
            int64_t nf = (int64_t)cur_frame + (int64_t)fdelta;
            while (nf < 0) nf += (int64_t)ps->total_frames;
            cur_frame = (uint32_t)((uint64_t)nf % (uint64_t)ps->total_frames);
            play_anchor_frame = cur_frame;
            play_anchor_ns    = now_ns();
        } else if (is_playing) {
            if (last_playing == 0) {
                play_anchor_frame = cur_frame;
                play_anchor_ns    = now_ns();
            }
            uint64_t dt_ns = now_ns() - play_anchor_ns;
            uint64_t adv = (dt_ns * (uint64_t)ps->fps_num) / ((uint64_t)ps->fps_den * 1000000000ULL);
            cur_frame = (uint32_t)((play_anchor_frame + adv) % (uint64_t)ps->total_frames);
        }

        uint32_t view_mode = g_player_view_mode & 3U;
        int need_io = (cur_frame != loaded_frame || ps->cur_clip_idx != loaded_clip);
        int need_redraw = need_io || (view_mode != last_view) || (is_playing != last_playing);

        if (!need_redraw) {
            sleep_us(4000U);
            continue;
        }

        uint64_t t0 = now_ns();
        if (need_io) {
            const uint8_t *ie = ps->idx_buf + (uint64_t)cur_frame * 16ULL;
            uint64_t foff = get_u64_le(ie + 0);
            uint32_t plen = get_u32_le(ie + 8);
            if (plen == 0U || plen > ps->frame_buf_cap) {
                sleep_us(10000U);
                continue;
            }
            uint8_t fhdr[64];
            if (fsys_pread_all(ps->fd, fhdr, 64U, foff) == 0 && get_u32_le(fhdr + 0) == kSrawFrameMagic) {
                uint32_t f_iso = get_u32_le(fhdr + 32);
                uint32_t f_sn  = get_u32_le(fhdr + 36);
                uint32_t f_sd  = get_u32_le(fhdr + 40);
                uint32_t f_sa  = get_u32_le(fhdr + 44);
                uint16_t f_wb  = (uint16_t)(fhdr[50] | ((uint16_t)fhdr[51] << 8));
                if (f_iso >= 40U) frame_iso = f_iso;
                if (f_sn > 0U && f_sd > 0U) { frame_sh_num = f_sn; frame_sh_den = f_sd; }
                frame_sh_ang = f_sa;
                if (f_wb >= 2000U && f_wb <= 12000U) frame_wb = f_wb;
            }
            if (fsys_pread_all(ps->fd, ps->frame_buf, plen, foff + (uint64_t)ps->frame_hdr_size) != 0) {
                sleep_us(10000U);
                continue;
            }
            loaded_frame = cur_frame;
            loaded_clip  = ps->cur_clip_idx;
        }
        uint64_t t1 = now_ns();

        player_render_frame_and_hud(ps, cur_frame, view_mode, is_playing,
                                    frame_iso, frame_sh_num, frame_sh_den, frame_sh_ang, frame_wb);
        if (g_host.present_player_frame) {
            g_host.present_player_frame(ps->fb);
        }
        uint64_t t2 = now_ns();

        if (need_io) io_us_sum += (t1 - t0) / 1000ULL;
        dec_us_sum += (t2 - t1) / 1000ULL;
        ++frames_rendered;
        last_view    = view_mode;
        last_playing = is_playing;

        if (frames_rendered == 1U || (frames_rendered % 15U) == 0U) {
            char pbuf[384];
            StrBuf psb;
            sb_init(psb, pbuf, sizeof(pbuf));
            sb_str(psb, "PLAYER_ACTIVE clip=");
            sb_str(psb, ps->clips[ps->cur_clip_idx].path);
            sb_str(psb, " clips=");
            sb_u64(psb, ps->clip_count);
            sb_str(psb, " fmt=");
            sb_u64(psb, ps->raw_fmt);
            sb_str(psb, " active=");
            sb_u64(psb, ps->active_w); sb_ch(psb, 'x'); sb_u64(psb, ps->active_h);
            sb_str(psb, " frame=");
            sb_u64(psb, cur_frame + 1U); sb_ch(psb, '/'); sb_u64(psb, ps->total_frames);
            sb_str(psb, " view=");
            sb_u64(psb, view_mode);
            sb_str(psb, " play=");
            sb_u64(psb, (uint64_t)is_playing);
            sb_str(psb, " iso=");
            sb_u64(psb, frame_iso);
            sb_str(psb, " sh=");
            sb_u64(psb, frame_sh_num); sb_ch(psb, '/'); sb_u64(psb, frame_sh_den);
            sb_str(psb, " wb=");
            sb_u64(psb, frame_wb);
            sb_str(psb, " slog3=");
            sb_u64(psb, (ps->color_hint & 4U) ? 1ULL : 0ULL);
            sb_str(psb, " io_us=");
            sb_u64(psb, io_us_sum / (uint64_t)frames_rendered);
            sb_str(psb, " dec_us=");
            sb_u64(psb, dec_us_sum / (uint64_t)frames_rendered);
            sb_str(psb, " rendered=");
            sb_u64(psb, frames_rendered);
            sb_ch(psb, '\n');
            write_player_status_file(psb.buf, (uint32_t)psb.len);
        }
    }

    g_player_state = 3U;
    {
        char pbuf[256];
        StrBuf psb;
        sb_init(psb, pbuf, sizeof(pbuf));
        sb_str(psb, "PLAYER_STOPPED clip=");
        sb_str(psb, ps->clips[ps->cur_clip_idx].path);
        sb_str(psb, " rendered=");
        sb_u64(psb, frames_rendered);
        sb_str(psb, " io_us=");
        sb_u64(psb, frames_rendered ? (io_us_sum / frames_rendered) : 0ULL);
        sb_str(psb, " dec_us=");
        sb_u64(psb, frames_rendered ? (dec_us_sum / frames_rendered) : 0ULL);
        sb_ch(psb, '\n');
        write_player_status_file(psb.buf, (uint32_t)psb.len);
    }

    player_close_clip(ps);
    g_host.sc4(215, idx_mr, (long)ps->idx_buf_cap, 0, 0);
    g_host.sc4(215, fb_mr, (long)ps->frame_buf_cap, 0, 0);
    g_host.sc4(215, ps_mr, (long)((sizeof(PlayerSession) + 4095ULL) & ~4095ULL), 0, 0);

    __sync_synchronize();
    g_player_stop_req = 0U;
    g_player_state = 0U;
    return 0;
}

static inline int is_player_active(void) {
    uint32_t st = g_player_state;
    return (st == 1U || st == 2U) ? 1 : 0;
}

static inline int player_open(void) {
    if (!g_host_ready || g_rec_state != 0U) return -1;
    if (!__sync_bool_compare_and_swap(&g_player_state, 0U, 1U)) return -2;
    g_player_stop_req   = 0U;
    g_player_playing    = 1U;
    g_player_step_delta = 0;
    g_player_clip_delta = 0;
    uint64_t tid = 0;
    if (g_host.pthread_create_fn(&tid, 0, sraw_player_thread, 0) != 0) {
        g_player_state = 0U;
        return -3;
    }
    return 0;
}

static inline void player_close(void) {
    if (g_player_state == 1U || g_player_state == 2U) {
        g_player_stop_req = 1U;
        __sync_synchronize();
    }
}

static inline void player_toggle_pause(void) {
    g_player_playing = (g_player_playing == 0U) ? 1U : 0U;
    __sync_synchronize();
}

static inline void player_step_frames(int32_t delta) {
    __sync_fetch_and_add(&g_player_step_delta, delta);
}

static inline void player_switch_clip(int32_t delta) {
    __sync_fetch_and_add(&g_player_clip_delta, delta);
}

static inline void player_cycle_view(void) {
    g_player_view_mode = (g_player_view_mode + 1U) & 3U;
    __sync_synchronize();
}

static inline void player_set_view(uint32_t v) {
    g_player_view_mode = v & 3U;
    __sync_synchronize();
}

static inline void save_persisted_rec_mode(uint32_t mode) {
    if (!g_host_ready || mode > 3U) return;
    char buf[2];
    buf[0] = (char)('0' + mode);
    buf[1] = '\n';
    long fd = g_host.sc4(56, -100, (long)"/tmp/jiritsu/sraw_mode.cfg", 1 | 64 | 512, 0644);
    if (fd >= 0) {
        g_host.sc4(64, fd, (long)buf, 2, 0);
        g_host.sc4(57, fd, 0, 0, 0);
    }
    // Also persist across Power OFF / battery pulls ONLY when Persistence v2 (/setting/mode) is installed
    long pchk = g_host.sc4(56, -100, (long)"/setting/mode/og_menu_daemon.so", 0, 0);
    if (pchk >= 0) {
        g_host.sc4(57, pchk, 0, 0, 0);
        long pfd = g_host.sc4(56, -100, (long)"/setting/mode/sraw_mode.cfg", 1 | 64 | 512, 0644);
        if (pfd >= 0) {
            g_host.sc4(64, pfd, (long)buf, 2, 0);
            g_host.sc4(57, pfd, 0, 0, 0);
        }
    }
}

static inline uint32_t load_persisted_rec_mode(void) {
    if (!g_host_ready) return 0U;
    static const char *const kPaths[2] = {
        "/tmp/jiritsu/sraw_mode.cfg",
        "/setting/mode/sraw_mode.cfg"
    };
    for (int i = 0; i < 2; ++i) {
        long fd = g_host.sc4(56, -100, (long)kPaths[i], 0, 0);
        if (fd >= 0) {
            char ch = 0;
            long n = g_host.sc4(63, fd, (long)&ch, 1, 0);
            g_host.sc4(57, fd, 0, 0, 0);
            if (n == 1 && ch >= '0' && ch <= '3') {
                return (uint32_t)(ch - '0');
            }
        }
    }
    return 0U;
}

// Public API called by og_menu_daemon.cpp
static inline void init(const HostHooks &hooks) {
    g_host = hooks;
    g_host_ready = 1;
    init_rdc5_fast_luts();
    uint32_t saved_mode = load_persisted_rec_mode();
    g_rec_mode = saved_mode;
    if (saved_mode > 0U) {
        save_persisted_rec_mode(saved_mode); // Sync /tmp/jiritsu -> /setting/mode when persistent mode is armed
    }
    if (g_host.appfw_base) {
        *(volatile uint32_t *)(g_host.appfw_base + 0x7f88c58) = saved_mode;
        *(volatile uint32_t *)(g_host.appfw_base + 0x7f88c60) = saved_mode;
    }
    install_mpr_fsys_hooks();
    update_hud_text();
}

static inline void ensure_mpr_hooks(void) {
    install_mpr_fsys_hooks();
}

static inline int is_mpr_recording(void) {
    return (g_mpr_mp4_active != 0U || g_mpr_pg_active != 0U || g_mpr_mrec_active != 0U) ? 1 : 0;
}

static inline uint32_t get_mode(void) { return g_rec_mode; }
static inline int is_busy(void) { return g_rec_state != 0U; }
static inline int is_recording(void) { return g_rec_state == 2U; }
static inline int is_recording_simultaneous(void) { return (g_rec_state != 0U && g_simultaneous_mp4 != 0U) ? 1 : 0; }
static inline uint64_t get_rec_start_ns(void) { return g_rec_start_ns; }
static inline void set_raw_fmt_override(uint32_t fmt) { g_force_raw_fmt_override = fmt; }

static inline const char *get_hud_text(int *out_is_rec, int *out_blink_on = 0) {
    if (out_is_rec) *out_is_rec = (g_rec_state == 2U) ? 1 : 0;
    if (out_blink_on) *out_blink_on = (g_hud_blink != 0U) ? 1 : 0;
    return g_hud_line[0] ? g_hud_line : 0;
}

static inline void set_mode(uint32_t mode, int show_toast, int persist_cfg = 1) {
    if (mode > 3U) mode = 0U;
    g_rec_mode = mode;
    if (g_host_ready && g_host.appfw_base) {
        *(volatile uint32_t *)(g_host.appfw_base + 0x7f88c58) = mode;
        *(volatile uint32_t *)(g_host.appfw_base + 0x7f88c60) = mode;
    }
    if (persist_cfg) {
        save_persisted_rec_mode(mode);
    }
    update_hud_text();
    if (show_toast && g_host_ready && g_host.show_toast) {
        static const char *const kLabels[4] = {
            "12-BIT SRAW: OFF (STOCK MP4)",
            "12-BIT SRAW: LT + MP4 (NATIVE PB)",
            "12-BIT SRAW: HQ + MP4 (CFEXPRESS)",
            "12-BIT SRAW: AUTO + MP4 (NATIVE PB)"
        };
        g_host.show_toast(kLabels[mode], (mode == 0U) ? 1300U : 1900U);
    }
}

static inline int request_start(uint32_t force_mode = 0U, int simultaneous_mp4 = 0) {
    if (!g_host_ready) return -1;
    if (force_mode != 0U && g_rec_mode == 0U) {
        set_mode(force_mode, 0);
    }
    if (!__sync_bool_compare_and_swap(&g_rec_state, 0U, 1U)) {
        return -2;
    }
    g_simultaneous_mp4       = simultaneous_mp4 ? 1U : 0U;
    g_stop_requested         = 0U;
    g_sraw_pg_stream_drained = 0U;
    g_sraw_file_closed       = 0U;
    __sync_synchronize();
    update_hud_text();
    uint64_t tid = 0;
    if (g_host.pthread_create_fn(&tid, 0, sraw_session_thread, 0) != 0) {
        g_sraw_pg_stream_drained = 1U;
        g_sraw_file_closed       = 1U;
        g_simultaneous_mp4       = 0U;
        g_rec_state              = 0U;
        __sync_synchronize();
        update_hud_text();
        return -3;
    }
    return 0;
}

static inline void request_stop(void) {
    if (g_rec_state == 1U || g_rec_state == 2U) {
        g_stop_requested = 1U;
        __sync_synchronize();
    }
}

static inline void toggle_recording(void) {
    if (g_rec_state == 1U || g_rec_state == 2U) {
        request_stop();
    } else if (g_rec_state == 0U) {
        request_start(g_rec_mode ? g_rec_mode : 3U);
    }
}

} // namespace sraw

#endif
