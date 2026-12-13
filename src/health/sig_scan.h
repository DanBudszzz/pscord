// PSCord - C11 masked byte-pattern scanner and prologue verifier.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#ifndef HUI_HEALTH_SIG_SCAN_H
#define HUI_HEALTH_SIG_SCAN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /* Scans [0, buf_len) for pattern (mask[i] != 0 means byte i must match).
     * Returns the offset only when there is a single unique match; returns -1
     * when there are 0 matches, >=2 ambiguous matches, or invalid inputs. */
    ptrdiff_t hui_sig_find_unique(const uint8_t *buf, size_t buf_len, const uint8_t *pattern,
                                  const uint8_t *mask, size_t pat_len);

    /* Returns 1 iff offset + pat_len <= buf_len and all unmasked bytes match. */
    int hui_sig_verify_at(const uint8_t *buf, size_t buf_len, size_t offset, const uint8_t *pattern,
                          const uint8_t *mask, size_t pat_len);

    /* Writes the first 16 lowercase hex chars of SHA-256(data, len) + NUL. */
    void hui_health_sha256_prefix(const void *data, size_t len, char out_hex17[17]);

#ifdef __cplusplus
}
#endif

#endif
