// PSCord - Go Live hardware capture interface.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Ported from ps5-discord-ng's stream/stream_avcap.h (MIT, Copyright (c) 2026
// geodox).
#ifndef STREAM_AVCAP_H
#define STREAM_AVCAP_H

#include <stddef.h>
#include <stdint.h>

typedef struct stream_avcap_cfg
{
    uint32_t width;     /* 1280 or 1920 */
    uint32_t height;    /* 720 or 1080 */
    uint32_t fps;       /* 30 or 60 */
    uint32_t bitrate;   /* bps, e.g. 5000000 */
    uint32_t audio_bps; /* Opus bitrate, e.g. 128000 */
    uint32_t source;    /* STREAM_AVCAP_SOURCE_GAME or _SCREEN */
} stream_avcap_cfg_t;

#define STREAM_AVCAP_SOURCE_GAME 0u
#define STREAM_AVCAP_SOURCE_SCREEN 1u

/* Scan-in tap selector for the field at block offset 0x2a4. 1 is the value the
 * game stream has always used here; 2 is the composited screen that still
 * shows the Home menu. The composited value comes from ps5-mcp's firmware
 * 13.00 finding (2 = composited, 3 = app surface) and is only tested with SDR
 * output there, so keep the proven selector for every other mode. */
static inline uint32_t stream_avcap_tap_selector(uint32_t vout_mode, uint32_t source)
{
    const uint32_t game = (vout_mode & 1u) ? 5u : ((vout_mode & 2u) ? 7u : 1u);
    if (source == STREAM_AVCAP_SOURCE_SCREEN && (vout_mode & 3u) == 0u)
        return 2u;
    return game;
}

typedef struct stream_avcap stream_avcap_t;

/* Returned by stream_avcap_read_video() when libSceAvcap2 answers 0x81950002 ("nothing to
 * read yet"). It is transient; the caller should poll again instead of ending the stream. */
#define STREAM_AVCAP_NOTHING (-0x1004)

#ifdef __cplusplus
extern "C"
{
#endif

    typedef struct stream_avcap_profile
    {
        int configured;
        int allow_video;
        int allow_screen;
        int use_block_1360;
        int needs_delta;
        uint32_t query_buffers_off;
        uint32_t stream_buffer_off;
        uint8_t query_prologue[16];
        size_t query_prologue_len;
        uint8_t stream_prologue[16];
        size_t stream_prologue_len;
    } stream_avcap_profile_t;

    typedef struct stream_avcap_probe_info
    {
        uint32_t fw_raw;
        char avcap_hash[17];
        char path_kind[24];
        int video_supported;
        int screen_supported;
        int qbuf_verified;
        int sbuf_verified;
        char detail[128];
    } stream_avcap_probe_info_t;

    /* Apply signed firmware profile overrides before or after global_init. */
    void stream_avcap_apply_profile(const stream_avcap_profile_t *prof);

    /* Read last probe summary (calls stream_avcap_global_init on first probe). */
    void stream_avcap_get_probe_info(stream_avcap_probe_info_t *out);

    /* Resolve libSceAvcap2 + libSceResourceArbitrator once per process. */
    int stream_avcap_global_init(void);

    /* Start HW H.264 video capture + share-ring float32 audio capture + Opus encoder. */
    stream_avcap_t *stream_avcap_open(const stream_avcap_cfg_t *cfg);

    /* Stop and release all handles + ResourceArbitrator(165) display slot. */
    void stream_avcap_close(stream_avcap_t *cap);

    /* Request an immediate IDR keyframe from the HW encoder. */
    void stream_avcap_request_keyframe(stream_avcap_t *cap);

    /* Debug/acceptance: write the next IDR (Annex-B, SPS/PPS included) to path. */
    void stream_avcap_request_snapshot(const char *path);

    /* Latest one-second PCM level from the game/system mix. */
    float stream_avcap_pcm_peak(void);
    float stream_avcap_pcm_mean(void);

    /* Blocking read of one Annex-B H.264 frame (SPS+PPS auto-prepended before IDR).
     * Returns frame length in bytes, 0 on privacy-guard skip, or <0 on fatal error.
     */
    int stream_avcap_read_video(stream_avcap_t *cap, uint8_t *out, size_t out_cap, int *is_keyframe,
                                uint64_t *pts_us);

    /* Opens audio capture if it is not running yet (it fails while no game is
     * running). Returns 1 when audio is running. Call from the audio pump only. */
    int stream_avcap_ensure_audio(stream_avcap_t *cap);

    /* Blocking read of one 20ms Opus packet (48kHz stereo, 960 samples).
     * Returns packet length in bytes, or <0 on fatal error.
     */
    int stream_avcap_read_audio_opus(stream_avcap_t *cap, uint8_t *out, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif
