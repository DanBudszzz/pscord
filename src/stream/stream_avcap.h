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
} stream_avcap_cfg_t;

typedef struct stream_avcap stream_avcap_t;

/* Returned by stream_avcap_read_video() when libSceAvcap2 answers 0x81950002 ("nothing to
 * read yet"). It is transient; the caller should poll again instead of ending the stream. */
#define STREAM_AVCAP_NOTHING (-0x1004)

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

#endif
