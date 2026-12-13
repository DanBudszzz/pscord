// PSCord - Go Live hardware capture (video H.264 + game audio Opus).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Ported from ps5-discord-ng's stream/stream_avcap.c (MIT, Copyright (c) 2026
// geodox) for PSCord's background daemon.

#include "stream_avcap.h"
#include "health/sig_scan.h"
#include "stream_log.h"

#include <opus/opus.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int sceKernelLoadStartModule(const char *path, size_t args, const void *argp, uint32_t flags,
                                    const void *opts, int *res);

typedef int (*fn_init_t)(void);
typedef int (*fn_term_t)(void);
typedef int (*fn_get_support_t)(void *info32);
typedef int (*fn_get_vout_mode_t)(uint32_t *mode);
typedef int (*fn_query_mem_t)(const void *q90, uint64_t *size_a, uint64_t *size_b);
typedef int (*fn_alloc_mem_t)(uint64_t size_a, uint64_t size_b, void *out_a, void *out_b);
typedef int (*fn_free_mem_t)(void *a, void *b);
typedef int (*fn_open_video_t)(uint64_t *handle, const void *block, uint32_t flags);
typedef int (*fn_open_audio_t)(uint64_t *handle, const void *params, uint32_t flags);
typedef int (*fn_start_t)(uint64_t handle);
typedef int (*fn_stop_t)(uint64_t handle);
typedef int (*fn_close_t)(uint64_t handle);
typedef int (*fn_get_non_vcl2_t)(const void *req28, void *out1a8);
typedef int (*fn_read_video_t)(uint64_t handle, void *buf, uint64_t cap, void *info70, int flags);
typedef int (*fn_read_audio_t)(uint64_t handle, void *buf, uint64_t cap, void *info10, int flags);
typedef int (*fn_req_keyframe_t)(uint64_t handle);
typedef int (*fn_enable_scan_t)(void);
typedef int (*fn_set_bitrate_t)(uint64_t handle, const void *params);
/* 13.60-only internals of libSceAvcap2 (offsets from its image, see dcord #13). */
typedef int (*fn_buf_query_t)(const void *in, void *out1, void *out2);
typedef int (*fn_stream_buf_t)(uint64_t handle, void *out_ptr, void *out_size);

typedef int (*fn_ra_slot_t)(uint32_t fid, uint32_t *slot, uint32_t *x);
typedef int (*fn_ra_change_state_t)(uint32_t fid, const char *state, uint32_t arg3, uint32_t pid);

#define RA_FID_SCREEN_SHARE 165u /* 0xa5: SCE_RESOURCE_ARBITRATOR_FEATURE_ID_SCREEN_SHARE */

/* libSceAvcap2 13.60 internals the encoder service sits behind (offsets read from its image). */
#define AVCAP2_QUERY_BUFFERS 0x1b90
#define AVCAP2_STREAM_BUFFER 0x1dc0

static struct
{
    int loaded;
    int is_1360;     /* 13.60+ parameter-block layout */
    int needs_delta; /* 13.40+ shifted 13.00-style layout */
    intptr_t lib_base;
    fn_init_t Initialize;
    fn_term_t Terminate;
    fn_get_support_t GetSupportInformation;
    fn_get_vout_mode_t GetVideoOutMode;
    fn_query_mem_t QueryVideoEncoderMemorySize;
    fn_alloc_mem_t AllocateVideoEncoderMemory;
    fn_free_mem_t FreeEncoderVideoMemory;
    fn_open_video_t OpenVideo;
    fn_open_audio_t OpenAudio;
    fn_start_t Start;
    fn_stop_t Stop;
    fn_close_t Close;
    fn_get_non_vcl2_t GetNonVclNalUnitStream2;
    fn_read_video_t ReadVideo;
    fn_read_audio_t ReadAudio;
    fn_req_keyframe_t RequestKeyFrame;
    fn_enable_scan_t EnableScanInEncode;
    fn_set_bitrate_t SetVideoBitrate;
    fn_buf_query_t QueryBuffers;
    fn_stream_buf_t StreamBuffer;
    fn_ra_slot_t ra_slot;
    fn_ra_change_state_t ra_change_state;
} g_av;

/* Acceptance-test snapshot: the video pump asks for the next IDR and this writes it
 * to the path with SPS/PPS prepended, so the host can decode a real frame. */
static pthread_mutex_t g_snap_mtx = PTHREAD_MUTEX_INITIALIZER;
static char g_snap_path[256];
static int g_snap_pending;

/* Latest one-second PCM level, exposed for /api/status and the self-test. */
static volatile float g_pcm_peak;
static volatile float g_pcm_mean;

float stream_avcap_pcm_peak(void)
{
    return g_pcm_peak;
}
float stream_avcap_pcm_mean(void)
{
    return g_pcm_mean;
}

struct stream_avcap
{
    stream_avcap_cfg_t cfg;
    uint64_t vh;
    uint64_t ah;
    int v_started;
    int a_started;
    int av_inited;
    int ra_started;
    int have_enc_mem;
    uint8_t enc_mem[0x50];

    /* Cached SPS / PPS (raw NAL bytes without start code) */
    uint8_t sps[0x80];
    size_t sps_len;
    uint8_t pps[0x80];
    size_t pps_len;

    /* Aligned read buffers */
    uint8_t *vbuf;
    size_t vcap;
    uint8_t *abuf;
    size_t acap;

    /* 48kHz stereo float32 ring -> 960-sample Opus frames */
    float pcm_ring[4096 * 2];
    size_t pcm_frames;
    OpusEncoder *opus;
};

static inline void put32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}
static inline void put64(uint8_t *p, uint64_t v)
{
    memcpy(p, &v, 8);
}
static inline uint32_t get32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static inline uint64_t get64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static stream_avcap_profile_t g_profile;
static stream_avcap_probe_info_t g_probe;

static int verify_helper_prologue(pid_t me, intptr_t lib_base, uint32_t offset,
                                  const uint8_t *expected, size_t expected_len)
{
    if (lib_base <= 0 || offset == 0)
        return 0;
    uint8_t bytes[16] = {0};
    if (mdbg_copyout(me, lib_base + (intptr_t)offset, bytes, sizeof(bytes)) != 0)
        return 0;
    if (expected && expected_len > 0)
    {
        if (expected_len > sizeof(bytes))
            return 0;
        return hui_sig_verify_at(bytes, sizeof(bytes), 0, expected, NULL, expected_len);
    }
    /* Default sanity check when using built-in 13.60 offsets: verify standard
     * Orbis x86-64 function entry prologue (push rbp; mov rbp,rsp or endbr64). */
    static const uint8_t kPushRbp[4] = {0x55, 0x48, 0x89, 0xe5};
    static const uint8_t kEndbr64[4] = {0xf3, 0x0f, 0x1e, 0xfa};
    return hui_sig_verify_at(bytes, sizeof(bytes), 0, kPushRbp, NULL, sizeof(kPushRbp)) ||
           hui_sig_verify_at(bytes, sizeof(bytes), 0, kEndbr64, NULL, sizeof(kEndbr64));
}

void stream_avcap_apply_profile(const stream_avcap_profile_t *prof)
{
    if (prof)
        g_profile = *prof;
    else
        memset(&g_profile, 0, sizeof(g_profile));
    g_av.loaded = 0;
}

void stream_avcap_get_probe_info(stream_avcap_probe_info_t *out)
{
    if (!out)
        return;
    if (!g_av.loaded)
        (void)stream_avcap_global_init();
    *out = g_probe;
}

int stream_avcap_global_init(void)
{
    if (g_av.loaded)
        return 0;

    memset(&g_probe, 0, sizeof(g_probe));
    g_av.QueryBuffers = NULL;
    g_av.StreamBuffer = NULL;
    g_av.lib_base = 0;

    uint32_t fw_raw = kernel_get_fw_version();
    uint32_t fw_hi = (fw_raw >> 16) & 0xffff;
    g_probe.fw_raw = fw_raw;

    if (g_profile.configured)
    {
        g_av.needs_delta = g_profile.needs_delta;
        g_av.is_1360 = g_profile.use_block_1360;
        g_probe.video_supported = g_profile.allow_video;
        g_probe.screen_supported = g_profile.allow_screen;
        snprintf(g_probe.path_kind, sizeof(g_probe.path_kind), "%s",
                 !g_profile.allow_video     ? "disabled"
                 : g_profile.use_block_1360 ? "block_1360"
                 : g_profile.needs_delta    ? "delta_1340"
                                            : "base");
    }
    else
    {
        g_av.needs_delta = (fw_hi >= 0x1340 && fw_hi <= 0x1360);
        g_av.is_1360 = (fw_hi == 0x1360);
        if (fw_hi == 0x1160 || fw_hi == 0x1300 || fw_hi == 0x1320)
        {
            g_probe.video_supported = 1;
            g_probe.screen_supported = 1;
            snprintf(g_probe.path_kind, sizeof(g_probe.path_kind), "base");
        }
        else if (fw_hi == 0x1340 || fw_hi == 0x1342)
        {
            g_probe.video_supported = 1;
            g_probe.screen_supported = 1;
            snprintf(g_probe.path_kind, sizeof(g_probe.path_kind), "delta_1340");
        }
        else if (fw_hi == 0x1360)
        {
            g_probe.video_supported = 1;
            g_probe.screen_supported = 0;
            snprintf(g_probe.path_kind, sizeof(g_probe.path_kind), "block_1360");
        }
        else
        {
            g_probe.video_supported = 0;
            g_probe.screen_supported = 0;
            snprintf(g_probe.path_kind, sizeof(g_probe.path_kind), "unsupported");
            snprintf(g_probe.detail, sizeof(g_probe.detail),
                     "fw %#x unmapped; failing closed until signed profile arrives", fw_raw);
        }
    }

    slog("[avcap] fw=%#x path=%s supported=%d pid=%d\n", fw_raw, g_probe.path_kind,
         g_probe.video_supported, (int)getpid());

    int res = 0;
    pid_t me = getpid();
    sceKernelLoadStartModule("/system/common/lib/libSceLibcInternal.sprx", 0, NULL, 0, NULL, &res);
    sceKernelLoadStartModule("/system/common/lib/libSceIpmi.sprx", 0, NULL, 0, NULL, &res);
    sceKernelLoadStartModule("/system/common/lib/libSceAvSetting.sprx", 0, NULL, 0, NULL, &res);
    int h_ra = sceKernelLoadStartModule("/system/common/lib/libSceResourceArbitrator.sprx", 0, NULL,
                                        0, NULL, &res);
    if (h_ra >= 0)
    {
        g_av.ra_slot = (fn_ra_slot_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "rMJnXXj6GIo");
        g_av.ra_change_state =
            (fn_ra_change_state_t)kernel_dynlib_resolve(me, (uint32_t)h_ra, "CYjfezkWcaE");
    }

    int h =
        sceKernelLoadStartModule("/system/common/lib/libSceAvcap2.sprx", 0, NULL, 0, NULL, &res);
    if (h < 0)
    {
        slog("[avcap] LoadStart libSceAvcap2.sprx failed: %#x\n", h);
        g_probe.video_supported = 0;
        snprintf(g_probe.detail, sizeof(g_probe.detail), "LoadStart libSceAvcap2 failed (%#x)", h);
        return -1;
    }

    uint32_t hm = 0;
    if (kernel_dynlib_handle(me, "libSceAvcap2.sprx", &hm) == 0)
        g_av.lib_base = kernel_dynlib_mapbase_addr(me, hm);
    if (g_av.lib_base > 0)
    {
        uint8_t *sample = (uint8_t *)malloc(65536);
        if (sample)
        {
            size_t got = 0;
            for (size_t off = 0; off < 65536; off += 4096)
            {
                if (mdbg_copyout(me, g_av.lib_base + (intptr_t)off, sample + off, 4096) != 0)
                    break;
                got += 4096;
            }
            if (got > 0)
                hui_health_sha256_prefix(sample, got, g_probe.avcap_hash);
            free(sample);
        }
    }

#define R(field, nid)                                                                              \
    do                                                                                             \
    {                                                                                              \
        g_av.field = (void *)kernel_dynlib_resolve(me, (uint32_t)h, nid);                          \
        if (!g_av.field)                                                                           \
        {                                                                                          \
            slog("[avcap] FAIL resolve %s (%s)\n", #field, nid);                                   \
            g_probe.video_supported = 0;                                                           \
            snprintf(g_probe.detail, sizeof(g_probe.detail), "missing NID %s", #field);            \
            return -1;                                                                             \
        }                                                                                          \
    } while (0)

    R(Initialize, "svzPXluOz8U");
    R(Terminate, "gojqghDU+1Y");
    R(GetSupportInformation, "RW88AiwmL+Y");
    R(GetVideoOutMode, "DHFDHdKAr9U");
    R(QueryVideoEncoderMemorySize, "Dht3tcbRoEY");
    R(AllocateVideoEncoderMemory, "CYgd06bO5q0");
    R(FreeEncoderVideoMemory, "96UQhNnBlxc");
    R(OpenVideo, "4jwUgirLFrA");
    R(OpenAudio, "3nHpE7Dp5SE");
    R(Start, "8CGNCwBsItI");
    R(Stop, "Z5dKK0xnQ8g");
    R(Close, "tR7gPe1i8hw");
    R(GetNonVclNalUnitStream2, "VAFgNc0Pfp8");
    R(ReadVideo, "pN0hIQZsMzc");
    R(ReadAudio, "WhsHggqdwcg");
    R(RequestKeyFrame, "YaXDckFygvw");
#undef R

    /* Optional 13.60 entry points and guarded helper offsets verified before call. */
    g_av.EnableScanInEncode =
        (fn_enable_scan_t)kernel_dynlib_resolve(me, (uint32_t)h, "HrGLkn9o4MY");
    g_av.SetVideoBitrate = (fn_set_bitrate_t)kernel_dynlib_resolve(me, (uint32_t)h, "iy6ZcsdeoMk");
    if (g_av.is_1360 && g_probe.video_supported)
    {
        const int allow_builtin_1360 = (fw_hi == 0x1360);
        const uint32_t q_off = (g_profile.configured && g_profile.query_buffers_off)
                                   ? g_profile.query_buffers_off
                                   : (allow_builtin_1360 ? AVCAP2_QUERY_BUFFERS : 0u);
        const uint32_t s_off = (g_profile.configured && g_profile.stream_buffer_off)
                                   ? g_profile.stream_buffer_off
                                   : (allow_builtin_1360 ? AVCAP2_STREAM_BUFFER : 0u);
        g_probe.qbuf_verified =
            (q_off != 0)
                ? verify_helper_prologue(me, g_av.lib_base, q_off,
                                         g_profile.configured ? g_profile.query_prologue : NULL,
                                         g_profile.configured ? g_profile.query_prologue_len : 0)
                : 0;
        g_probe.sbuf_verified =
            (s_off != 0)
                ? verify_helper_prologue(me, g_av.lib_base, s_off,
                                         g_profile.configured ? g_profile.stream_prologue : NULL,
                                         g_profile.configured ? g_profile.stream_prologue_len : 0)
                : 0;
        if (g_probe.qbuf_verified)
            g_av.QueryBuffers = (fn_buf_query_t)(void *)(g_av.lib_base + q_off);
        if (g_probe.sbuf_verified)
            g_av.StreamBuffer = (fn_stream_buf_t)(void *)(g_av.lib_base + s_off);
        if (!g_probe.qbuf_verified || !g_probe.sbuf_verified)
        {
            g_probe.video_supported = 0;
            snprintf(g_probe.detail, sizeof(g_probe.detail),
                     "13.60 helper offsets missing or prologue failed (fw=%#x q=%d s=%d hash=%s)",
                     fw_hi, g_probe.qbuf_verified, g_probe.sbuf_verified, g_probe.avcap_hash);
        }
        else
        {
            snprintf(g_probe.detail, sizeof(g_probe.detail), "13.60 helpers verified (hash=%s)",
                     g_probe.avcap_hash);
        }
        slog("[avcap] 13.60 fw=%#x hash=%s lib=%p qbuf=%p(%d) sbuf=%p(%d)\n", fw_hi,
             g_probe.avcap_hash, (void *)g_av.lib_base, (void *)g_av.QueryBuffers,
             g_probe.qbuf_verified, (void *)g_av.StreamBuffer, g_probe.sbuf_verified);
    }
    else if (g_profile.configured && !g_profile.allow_video && g_probe.detail[0] == '\0')
    {
        snprintf(g_probe.detail, sizeof(g_probe.detail),
                 "capture disabled by profile (fw=%#x hash=%s)", fw_hi, g_probe.avcap_hash);
    }

    if (!g_av.EnableScanInEncode)
        slog("[avcap] EnableScanInEncode not resolved (continuing)\n");

    g_av.loaded = 1;
    slog("[avcap] resolved libSceAvcap2 + ResourceArbitrator NIDs (hash=%s)\n", g_probe.avcap_hash);
    return 0;
}

/* ---- 13.60 parameter block (ported from dcord #13 / Booskazed community) ----------------
 * SceRemotePlay builds this 0x2e8-byte block for libSceAvcap2 13.60. Offsets are the block's
 * own: dcord keeps the leading 8-byte output slot in front of its array, but this code passes
 * the block pointer straight to OpenVideo, so every dcord offset is shifted down by 8 here.
 */
static void build_block_1360(uint8_t *p, const stream_avcap_cfg_t *cfg, uint32_t mode,
                             uint32_t feature, const uint8_t *buf1, const uint8_t *buf2)
{
    const uint32_t res_code = (cfg->height >= 1080) ? 4u : 3u;
    const uint32_t fps_flag = (cfg->fps >= 60) ? 1u : 0u;
    const uint32_t fps_num = (cfg->fps >= 60) ? 60u : 30u;
    const uint32_t bps = cfg->bitrate ? cfg->bitrate : 5000000u;
    const uint32_t kbps = bps / 1000u;
    const uint32_t per_frame =
        (uint32_t)(((uint64_t)bps * 1001ULL) / ((uint64_t)fps_num * 1000ULL));
    uint32_t budget = (uint32_t)(((uint64_t)(0x3c000u / fps_num) * 0x4444445ULL) >> 32);
    const float divided = (float)bps / 1.12f;
    uint32_t first = (uint32_t)(kbps * 0.262 + 1129.9);
    uint32_t second = (uint32_t)(kbps * 0.2103 + 554.98);
    if (budget > 0xffffu)
        budget = 0xffffu;
    if (first > 8192u)
        first = 8192u;
    if (second > 8192u)
        second = 8192u;

    memset(p, 0, 0x2e8);
    put64(p + 0x000, 0x2e8);
    put64(p + 0x008, 0x28);
    put32(p + 0x014, 2); /* encoder variant SceRemotePlay configures */
    put32(p + 0x018, res_code);
    put32(p + 0x01c, fps_flag);
    put32(p + 0x028, feature);
    put64(p + 0x030, 0x58);
    put64(p + 0x038, 0x18);
    p[0x040] = 1;
    put32(p + 0x044, budget);
    put32(p + 0x048, 1);
    put32(p + 0x04c, 8192);
    put64(p + 0x050, 0x10);
    p[0x058] = 1;
    put32(p + 0x05c, 9);
    put64(p + 0x060, 0x18);
    p[0x068] = 1;
    put64(p + 0x088, 0x30);
    put64(p + 0x0b8, 0xe8);
    put64(p + 0x0c0, 0x20);
    put32(p + 0x0c8, (uint32_t)divided);
    put32(p + 0x0cc, bps);
    put32(p + 0x0d0, per_frame);
    put32(p + 0x0d4, 0x23); /* the word that makes 13.60 accept the block */
    put32(p + 0x0d8, 0x33);
    put64(p + 0x0e0, 0x20);
    p[0x0e8] = 1;
    put32(p + 0x0ec, first);
    put32(p + 0x0f0, second);
    put32(p + 0x0f4, budget);
    put32(p + 0x0f8, 1);
    put32(p + 0x0fc, 8192);
    put64(p + 0x100, 0x20);
    p[0x108] = 1;
    put32(p + 0x10c, per_frame >> 3);
    put64(p + 0x120, 0x18);
    p[0x128] = 1;
    put32(p + 0x12c, 0x19);
    put32(p + 0x130, fps_num);
    put64(p + 0x188, 0x10);
    if (buf1 && buf2)
    {
        put64(p + 0x1a0, 0x50);
        put32(p + 0x1a8, 1);
        memcpy(p + 0x1b0, buf1, 0x20);
        memcpy(p + 0x1d0, buf2, 0x20);
    }
    put64(p + 0x1f0, 0xf8);
    put64(p + 0x1f8, 0x28);
    put32(p + 0x20c, 384);
    put32(p + 0x210, 352);
    put32(p + 0x214, 512);
    put64(p + 0x218, 278528);
    put64(p + 0x220, 0x88);
    /* 0x238 / 0x23c stay 0.0: that is what a running SceRemotePlay session holds. */
    put32(p + 0x2a8, mode);
    put32(p + 0x2ac, 2);
    put64(p + 0x2b0, 0x10);
    put32(p + 0x2b8, 1);
    p[0x2bc] = 1;
    put64(p + 0x2c0, 0x10);
    p[0x2c8] = 1;
    put32(p + 0x2cc, fps_num == 30 ? 0x37u : 0x6eu);
}

/* The two 0x20-byte buffer descriptors the 13.60 service hands back for this block. */
static int avcap_query_buffers(uint8_t out1[0x20], uint8_t out2[0x20],
                               const stream_avcap_cfg_t *cfg, uint32_t mode, uint32_t feature)
{
    if (!g_av.QueryBuffers)
        return -1;
    uint8_t blk[0x2e8], in[0x90];
    memset(out1, 0, 0x20);
    memset(out2, 0, 0x20);
    build_block_1360(blk, cfg, mode, feature, NULL, NULL);
    memset(in, 0, sizeof(in));
    put64(in, 0x90);
    memcpy(in + 8, blk + 0x08, 0x80);
    int rc = g_av.QueryBuffers(in, out1, out2);
    slog("[avcap] 13.60 buffer query -> %#x\n", rc);
    return rc >= 0 ? 0 : -1;
}

/* Fill the encoder's stream buffer with 0x80 before Start, as SceRemotePlay does. */
static void avcap_prepare_stream_buffer(uint64_t handle)
{
    if (!g_av.StreamBuffer || !handle)
        return;
    uint8_t out[16];
    memset(out, 0, sizeof(out));
    int rc = g_av.StreamBuffer(handle, out, out + 8);
    if (rc < 0)
    {
        slog("[avcap] 13.60 stream buffer getter -> %#x\n", rc);
        return;
    }
    uint64_t ptr = 0, size = 0;
    memcpy(&ptr, out, 8);
    memcpy(&size, out + 8, 8);
    if (!ptr || !size || size > (64u << 20))
    {
        slog("[avcap] 13.60 stream buffer ptr=%#lx size=%llu (skipped)\n", (unsigned long)ptr,
             (unsigned long long)size);
        return;
    }
    memset((void *)(uintptr_t)ptr, 0x80, (size_t)size);
    slog("[avcap] 13.60 stream buffer filled %llu bytes at %#lx\n", (unsigned long long)size,
         (unsigned long)ptr);
}

/* Open + Start on 13.60 the way SceRemotePlay does: service buffers, stream-buffer fill,
 * no bitrate call for the first tries. Closes and reopens when Start is refused. */
static int open_video_1360(stream_avcap_t *c, uint32_t mode, uint32_t feature)
{
    const stream_avcap_cfg_t *cfg = &c->cfg;
    uint8_t blk[0x2e8], buf1[0x20], buf2[0x20];
    const int have_bufs = (avcap_query_buffers(buf1, buf2, cfg, mode, feature) == 0);

    if (cfg->source == STREAM_AVCAP_SOURCE_SCREEN)
    {
        // This layout keeps the scan-in selector inside the 0x2a4 sub-block
        // that also carries the audio companion, and no composited value has
        // been mapped for it. Stay on the game surface instead of guessing.
        slog("[avcap] whole-screen capture is not mapped on 13.60+; using the game surface\n");
    }

    if (g_av.EnableScanInEncode)
    {
        int s = g_av.EnableScanInEncode();
        slog("[avcap] 13.60 EnableScanInEncode -> %#x\n", s);
    }

    int rc = -1;
    for (int pass = 0; pass < 2; pass++)
    {
        const int use_bufs = (pass == 0 && have_bufs);
        if (pass == 1 && !have_bufs)
            break;
        build_block_1360(blk, cfg, mode, feature, use_bufs ? buf1 : NULL, use_bufs ? buf2 : NULL);
        rc = g_av.OpenVideo(&c->vh, blk, 0);
        slog("[avcap] 13.60 OpenVideo(%s) %ux%u@%u %u bps -> %#x\n",
             use_bufs ? "service buffers" : "no buffers", cfg->width, cfg->height, cfg->fps,
             cfg->bitrate, rc);
        if (rc >= 0)
            break;
    }
    if (rc < 0)
        goto out;

    avcap_prepare_stream_buffer(c->vh);

    for (unsigned attempt = 0; attempt < 6; attempt++)
    {
        if (attempt >= 3 && g_av.SetVideoBitrate)
        {
            uint8_t rate[16];
            memset(rate, 0, sizeof(rate));
            put64(rate, 16);
            put32(rate + 8, cfg->bitrate);
            put32(rate + 12, cfg->bitrate);
            slog("[avcap] 13.60 SetVideoBitrate -> %#x\n", g_av.SetVideoBitrate(c->vh, rate));
        }
        rc = g_av.Start(c->vh);
        slog("[avcap] 13.60 Start try %u -> %#x\n", attempt + 1, rc);
        if (rc >= 0)
        {
            c->v_started = 1;
            goto out;
        }
        if (attempt + 1 >= 6)
            break;
        g_av.Close(c->vh);
        c->vh = 0;
        usleep(250000);
        for (int pass = 0; pass < 2; pass++)
        {
            const int use_bufs = (pass == 0 && have_bufs);
            if (pass == 1 && !have_bufs)
                break;
            build_block_1360(blk, cfg, mode, feature, use_bufs ? buf1 : NULL,
                             use_bufs ? buf2 : NULL);
            rc = g_av.OpenVideo(&c->vh, blk, 0);
            slog("[avcap] 13.60 reopen(%s) -> %#x\n", use_bufs ? "service buffers" : "no buffers",
                 rc);
            if (rc >= 0)
                break;
        }
        if (rc < 0)
            goto out;
        avcap_prepare_stream_buffer(c->vh);
    }
out:
    if (rc < 0)
    {
        if (c->vh)
        {
            g_av.Close(c->vh);
            c->vh = 0;
        }
        c->v_started = 0;
    }
    return rc;
}

static int open_audio(stream_avcap_t *c);

stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *cfg)
{
    if (!g_av.loaded && stream_avcap_global_init() != 0)
        return NULL;
    if (!g_probe.video_supported)
    {
        slog("[avcap] refused open: %s\n",
             g_probe.detail[0] ? g_probe.detail : "capture unsupported on this firmware");
        return NULL;
    }

    stream_avcap_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->cfg = *cfg;

    const int delta = g_av.needs_delta ? 8 : 0;
    const uint32_t res_code = (cfg->height >= 1080) ? 4u : 3u; /* 3=1280x720, 4=1920x1080 */
    const uint32_t fps_code = (cfg->fps >= 60) ? 1u : 0u;      /* 0=30fps, 1=60fps */
    const uint32_t fps_num = (cfg->fps >= 60) ? 60u : 30u;
    const uint32_t bitrate = cfg->bitrate ? cfg->bitrate : 5000000u;

    int rc = g_av.Initialize();
    if (rc < 0)
    {
        slog("[avcap] Initialize failed: %#x\n", rc);
        goto fail;
    }
    c->av_inited = 1;

    uint32_t vout_mode = 0;
    rc = g_av.GetVideoOutMode(&vout_mode);
    if (rc < 0)
    {
        slog("[avcap] GetVideoOutMode failed: %#x\n", rc);
        goto fail;
    }

    if (g_av.ra_change_state)
    {
        int crc = g_av.ra_change_state(RA_FID_SCREEN_SHARE, "RUNNING", 0, (uint32_t)getpid());
        slog("[avcap] RA ChangeState(165, RUNNING) -> %#x\n", crc);
        if (crc >= 0)
            c->ra_started = 1;
    }
    if (g_av.ra_slot)
    {
        uint32_t slot = 0xffffffffu, x = 0;
        int srs = g_av.ra_slot(RA_FID_SCREEN_SHARE, &slot, &x);
        slog("[avcap] RA slot(165) -> rc=%#x slot=%#x\n", srs, slot);
    }

    /* Fetch SPS/PPS */
    uint8_t nreq[0x28] = {0}, nout[0x1a8] = {0};
    put64(nreq + 0x00, 0x28);
    put32(nreq + 0x08, 0);
    put32(nreq + 0x0c, 5); /* profile 5 = ShareScreen */
    put32(nreq + 0x10, res_code);
    put32(nreq + 0x14, fps_code);
    put32(nreq + 0x1c, 0); /* codec 0 = H.264 */
    put32(nreq + 0x20, RA_FID_SCREEN_SHARE);
    rc = g_av.GetNonVclNalUnitStream2(nreq, nout);
    if (rc >= 0)
    {
        uint64_t sl = get64(nout + 0x10);
        uint64_t pl = get64(nout + 0x98);
        if (sl > 0 && sl <= sizeof(c->sps))
        {
            memcpy(c->sps, nout + 0x18, (size_t)sl);
            c->sps_len = (size_t)sl;
        }
        if (pl > 0 && pl <= sizeof(c->pps))
        {
            memcpy(c->pps, nout + 0xa0, (size_t)pl);
            c->pps_len = (size_t)pl;
        }
        slog("[avcap] SPS=%zu B PPS=%zu B\n", c->sps_len, c->pps_len);
    }

    int video_ok = 0;
    if (g_av.is_1360)
    {
        if (open_video_1360(c, vout_mode, RA_FID_SCREEN_SHARE) >= 0)
            video_ok = 1;
        else
            slog("[avcap] 13.60 path failed; trying the legacy block\n");
    }
    if (!video_ok)
    {
        /* Query & allocate encoder memory */
        uint8_t q[0x90];
        memset(q, 0, sizeof(q));
        put64(q + 0x00, 0x90);
        put64(q + 0x08, 0x28);
        put32(q + 0x10, 0);
        put32(q + 0x14, 5);
        put32(q + 0x18, res_code);
        put32(q + 0x1c, fps_code);
        put32(q + 0x24, 0);
        put32(q + 0x28, RA_FID_SCREEN_SHARE);
        put64(q + 0x30, 0x58);
        put64(q + 0x38, 0x18);
        put64(q + 0x50, 0x10);
        q[0x58] = 1;
        put32(q + 0x5c, 9);
        put64(q + 0x60, 0x18);
        q[0x68] = 1;
        put32(q + 0x6c, 0xdc);

        uint64_t size_a = 0, size_b = 0;
        rc = g_av.QueryVideoEncoderMemorySize(q, &size_a, &size_b);
        if (rc < 0 || size_a == 0)
        {
            slog("[avcap] QueryVideoEncoderMemorySize failed: %#x\n", rc);
            goto fail;
        }

        put64(c->enc_mem + 0x00, 0x50);
        put32(c->enc_mem + 0x08, 1);
        rc = g_av.AllocateVideoEncoderMemory(size_a, size_b, c->enc_mem + 0x10, c->enc_mem + 0x30);
        if (rc < 0)
        {
            slog("[avcap] AllocateVideoEncoderMemory failed: %#x\n", rc);
            goto fail;
        }
        c->have_enc_mem = 1;

        /* OpenVideo */
        uint8_t blk[0x300];
        memset(blk, 0, sizeof(blk));
        put64(blk + 0x000, (uint64_t)(0x2e0 + delta));
        put64(blk + 0x008, 0x28);
        put32(blk + 0x010, 0);
        put32(blk + 0x014, 5);
        put32(blk + 0x018, res_code);
        put32(blk + 0x01c, fps_code);
        put32(blk + 0x024, 0);
        put32(blk + 0x028, RA_FID_SCREEN_SHARE);

        put64(blk + 0x030, 0x58);
        put64(blk + 0x038, 0x18);
        put64(blk + 0x050, 0x10);
        blk[0x058] = 1;
        put32(blk + 0x05c, 9);
        put64(blk + 0x060, 0x18);
        blk[0x068] = 1;
        put32(blk + 0x06c, 0xdc);

        put64(blk + 0x088, 0x30);
        put32(blk + 0x090, 0xdc);

        uint32_t per_frame =
            (uint32_t)(((uint64_t)bitrate * 1001ULL) / ((uint64_t)fps_num * 1000ULL));
        put64(blk + 0x0b8, (uint64_t)(0xe0 + delta));
        put64(blk + 0x0c0, 0x20);
        put32(blk + 0x0c8, bitrate);
        put32(blk + 0x0cc, bitrate);
        put32(blk + 0x0d0, per_frame);
        put32(blk + 0x0d4, 0x23);
        put32(blk + 0x0d8, 0x33);
        put64(blk + 0x100, 0x20);
        blk[0x108] = 0;
        put32(blk + 0x10c, per_frame >> 3);

        memcpy(blk + 0x198 + delta, c->enc_mem, 0x50);
        put64(blk + 0x1e8 + delta, 8);
        put32(blk + 0x2a0 + delta, vout_mode);
        put32(blk + 0x2a4 + delta, stream_avcap_tap_selector(vout_mode, cfg->source));
        blk[0x2b4 + delta] = 1;

        rc = g_av.OpenVideo(&c->vh, blk, 0);
        if (rc < 0 && cfg->source == STREAM_AVCAP_SOURCE_SCREEN)
        {
            // The composited tap is only verified on another firmware; if this
            // one refuses it, keep the stream alive on the game surface rather
            // than ending Go Live.
            slog("[avcap] composite screen tap refused (%#x); using the game surface\n", rc);
            put32(blk + 0x2a4 + delta,
                  stream_avcap_tap_selector(vout_mode, STREAM_AVCAP_SOURCE_GAME));
            rc = g_av.OpenVideo(&c->vh, blk, 0);
        }
        if (rc < 0)
        {
            slog("[avcap] OpenVideo(%ux%u@%u %u bps) failed: %#x\n", cfg->width, cfg->height,
                 fps_num, bitrate, rc);
            goto fail;
        }
        rc = g_av.Start(c->vh);
        if (rc < 0)
        {
            slog("[avcap] Start(video) failed: %#x\n", rc);
            goto fail;
        }
        c->v_started = 1;
    }
    g_av.RequestKeyFrame(c->vh);

    rc = open_audio(c);
    if (rc < 0)
        slog("[avcap] audio capture not available yet: %#x (retrying while live)\n", rc);

    c->vcap = 0x17e800;
    c->vbuf = aligned_alloc(64, c->vcap);
    c->acap = 0x2000;
    c->abuf = aligned_alloc(64, c->acap);
    if (!c->vbuf || !c->abuf)
        goto fail;

    slog("[avcap] opened %ux%u@%u %u bps (vh=%#lx ah=%#lx opus=%p)\n", cfg->width, cfg->height,
         fps_num, bitrate, (unsigned long)c->vh, (unsigned long)c->ah, (void *)c->opus);
    return c;

fail:
    stream_avcap_close(c);
    return NULL;
}

/* OpenAudio: 48 kHz stereo float32 from the game/system mix. The block matches
 * BlueV's working avcap_library.cpp (channels @0x14, device @0x1c). This is the
 * layout validated on-console on 13.60; the old profile/format block failed
 * with 0x81950008 ("session ended") on 11.60.
 * On the Home screen OpenAudio returns 0x81950008 (busy) until a game runs. */
static int open_audio(stream_avcap_t *c)
{
    uint8_t ap[0x38] = {0};
    put64(ap + 0x00, 0x38);
    put64(ap + 0x08, 0x18);
    put32(ap + 0x14, 2);           /* channels */
    put32(ap + 0x1c, 0xffffffffu); /* device */
    uint64_t ah = 0;
    int rc = g_av.OpenAudio(&ah, ap, 0);
    if (rc < 0)
        return rc;
    rc = g_av.Start(ah);
    if (rc < 0)
    {
        g_av.Close(ah);
        return rc;
    }
    c->ah = ah;
    c->a_started = 1;
    if (!c->opus)
    {
        int oerr = 0;
        c->opus = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &oerr);
        if (c->opus && oerr == OPUS_OK)
        {
            opus_encoder_ctl(
                c->opus,
                OPUS_SET_BITRATE(c->cfg.audio_bps ? (opus_int32)c->cfg.audio_bps : 128000));
            opus_encoder_ctl(c->opus, OPUS_SET_COMPLEXITY(5));
            opus_encoder_ctl(c->opus, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
        }
        else
        {
            slog("[avcap] opus_encoder_create failed: %d\n", oerr);
        }
    }
    return 0;
}

int stream_avcap_ensure_audio(stream_avcap_t *c)
{
    if (!c)
        return 0;
    if (c->a_started)
        return 1;
    if (open_audio(c) < 0)
        return 0;
    slog("[avcap] audio capture opened\n");
    return 1;
}

void stream_avcap_close(stream_avcap_t *c)
{
    if (!c)
        return;
    if (c->v_started && c->vh)
        g_av.Stop(c->vh);
    if (c->vh)
        g_av.Close(c->vh);
    if (c->a_started && c->ah)
        g_av.Stop(c->ah);
    if (c->ah)
        g_av.Close(c->ah);
    if (c->have_enc_mem)
        g_av.FreeEncoderVideoMemory(c->enc_mem + 0x10, c->enc_mem + 0x30);
    if (c->av_inited)
        g_av.Terminate();
    if (c->ra_started && g_av.ra_change_state)
    {
        g_av.ra_change_state(RA_FID_SCREEN_SHARE, "STOP", 0, (uint32_t)getpid());
    }
    if (c->opus)
        opus_encoder_destroy(c->opus);
    free(c->vbuf);
    free(c->abuf);
    free(c);
}

void stream_avcap_request_keyframe(stream_avcap_t *c)
{
    if (c && c->v_started && c->vh)
    {
        g_av.RequestKeyFrame(c->vh);
    }
}

void stream_avcap_request_snapshot(const char *path)
{
    if (!path || !path[0])
        return;
    pthread_mutex_lock(&g_snap_mtx);
    snprintf(g_snap_path, sizeof(g_snap_path), "%s", path);
    g_snap_pending = 1;
    pthread_mutex_unlock(&g_snap_mtx);
}

static int starts_with_sps(const uint8_t *buf, size_t len)
{
    if (len < 5)
        return 0;
    if (buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 1)
        return (buf[4] & 0x1f) == 7;
    if (buf[0] == 0 && buf[1] == 0 && buf[2] == 1)
        return (buf[3] & 0x1f) == 7;
    return 0;
}

int stream_avcap_read_video(stream_avcap_t *c, uint8_t *out, size_t out_cap, int *is_keyframe,
                            uint64_t *pts_us)
{
    if (!c || !c->v_started)
        return -1;
    uint8_t info[0x70] = {0};
    int n = g_av.ReadVideo(c->vh, c->vbuf, c->vcap, info, 0 /* blocking */);
    if (n == (int)0x8195000e)
    {
        /* Privacy guard / blocked screen frame: skip without dying */
        return 0;
    }
    if (n == (int)0x81950002)
    {
        /* "Nothing to read yet": dcord re-reads instead of cutting a healthy live. */
        return STREAM_AVCAP_NOTHING;
    }
    if (n < 0)
        return n;

    int key = (get32(info + 0x14) != 0);
    if (!key && n >= 5 && c->vbuf[0] == 0 && c->vbuf[1] == 0 && c->vbuf[2] == 0 && c->vbuf[3] == 1)
    {
        if ((c->vbuf[4] & 0x1f) == 5)
            key = 1;
    }
    if (is_keyframe)
        *is_keyframe = key;
    if (pts_us)
        *pts_us = get64(info + 0x00);

    size_t pos = 0;
    if (key && !starts_with_sps(c->vbuf, (size_t)n) && c->sps_len > 0 && c->pps_len > 0)
    {
        static const uint8_t sc[4] = {0, 0, 0, 1};
        size_t hdr_need = 4 + c->sps_len + 4 + c->pps_len;
        if (hdr_need + (size_t)n <= out_cap)
        {
            memcpy(out + pos, sc, 4);
            pos += 4;
            memcpy(out + pos, c->sps, c->sps_len);
            pos += c->sps_len;
            memcpy(out + pos, sc, 4);
            pos += 4;
            memcpy(out + pos, c->pps, c->pps_len);
            pos += c->pps_len;
        }
    }
    if (pos + (size_t)n > out_cap)
        return -1;
    memcpy(out + pos, c->vbuf, (size_t)n);
    size_t total = pos + (size_t)n;

    if (key)
    {
        char spath[256];
        int snap = 0;
        pthread_mutex_lock(&g_snap_mtx);
        if (g_snap_pending)
        {
            snap = 1;
            memcpy(spath, g_snap_path, sizeof(spath));
            g_snap_pending = 0;
        }
        pthread_mutex_unlock(&g_snap_mtx);
        if (snap)
        {
            /* Write to .tmp then rename, so a reader never sees half an IDR. */
            char tmp[264];
            snprintf(tmp, sizeof(tmp), "%s.tmp", spath);
            FILE *f = fopen(tmp, "wb");
            if (f)
            {
                size_t w = fwrite(out, 1, total, f);
                fclose(f);
                if (rename(tmp, spath) == 0)
                {
                    slog("[avcap] snapshot IDR %zu B -> %s\n", w, spath);
                }
                else
                {
                    slog("[avcap] snapshot rename(%s) failed\n", spath);
                    unlink(tmp);
                }
            }
            else
            {
                slog("[avcap] snapshot open(%s) failed\n", tmp);
            }
        }
    }

    return (int)total;
}

int stream_avcap_read_audio_opus(stream_avcap_t *c, uint8_t *out, size_t out_cap)
{
    if (!c || !c->a_started || !c->opus)
        return -1;
    static int ended_logged;
    static uint64_t last_level_ms;

    while (c->pcm_frames < 960)
    {
        uint8_t ainfo[0x10] = {0};
        int n = g_av.ReadAudio(c->ah, c->abuf, c->acap, ainfo, 1 /* non-blocking, like BlueV */);
        if (n == (int)0x81950002 || n == (int)0x81950004)
        {
            /* nothing new yet / ring overrun: keep what is buffered, try again next tick */
            return 0;
        }
        if (n == (int)0x81950008)
        {
            /* session ended (game closed / capture torn down): video keeps running */
            if (!ended_logged)
            {
                slog("[avcap] audio session ended; continuing video-only\n");
                ended_logged = 1;
            }
            return 0;
        }
        if (n < 0)
            return n;
        if (n == 0)
            return 0; /* non-blocking read: nothing this tick */
        if (n > 0)
            ended_logged = 0;

        /* Once a second, log the actual PCM level. Packet counters alone cannot tell
         * a real game mix from encoded silence. */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
        if (now - last_level_ms >= 1000u)
        {
            const float *pcm = (const float *)c->abuf;
            size_t nsamp = (size_t)n / sizeof(float);
            float peak = 0.0f;
            double mean_abs = 0.0;
            for (size_t i = 0; i < nsamp; i++)
            {
                float a = pcm[i] < 0.0f ? -pcm[i] : pcm[i];
                if (a > peak)
                    peak = a;
                mean_abs += (double)a;
            }
            if (nsamp)
                mean_abs /= (double)nsamp;
            g_pcm_peak = peak;
            g_pcm_mean = (float)mean_abs;
            slog("[audio] pcm peak=%.4f mean_abs=%.4f samples=%zu\n", peak, mean_abs, nsamp);
            last_level_ms = now;
        }
        size_t got_frames = (size_t)n / (2 * sizeof(float));
        if (c->pcm_frames + got_frames > 4096)
        {
            /* Drop oldest to avoid overflow */
            c->pcm_frames = 0;
        }
        memcpy(c->pcm_ring + c->pcm_frames * 2, c->abuf, got_frames * 2 * sizeof(float));
        c->pcm_frames += got_frames;
    }

    int enc = opus_encode_float(c->opus, c->pcm_ring, 960, out, (opus_int32)out_cap);
    c->pcm_frames -= 960;
    if (c->pcm_frames > 0)
    {
        memmove(c->pcm_ring, c->pcm_ring + 960 * 2, c->pcm_frames * 2 * sizeof(float));
    }
    return enc;
}
