/* PSCord - C11 masked byte-pattern scanner and prologue verifier.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 */
#include "health/sig_scan.h"

static int match_at(const uint8_t *p, const uint8_t *pattern, const uint8_t *mask, size_t pat_len)
{
    for (size_t i = 0; i < pat_len; ++i)
    {
        if (!mask || mask[i])
        {
            if (p[i] != pattern[i])
                return 0;
        }
    }
    return 1;
}

ptrdiff_t hui_sig_find_unique(const uint8_t *buf, size_t buf_len, const uint8_t *pattern,
                              const uint8_t *mask, size_t pat_len)
{
    if (!buf || !pattern || pat_len == 0 || buf_len < pat_len)
        return -1;
    ptrdiff_t found = -1;
    const size_t limit = buf_len - pat_len;
    for (size_t i = 0; i <= limit; ++i)
    {
        if (match_at(buf + i, pattern, mask, pat_len))
        {
            if (found >= 0)
                return -1; /* ambiguous: refuse to guess between multiple sites */
            found = (ptrdiff_t)i;
        }
    }
    return found;
}

int hui_sig_verify_at(const uint8_t *buf, size_t buf_len, size_t offset, const uint8_t *pattern,
                      const uint8_t *mask, size_t pat_len)
{
    if (!buf || !pattern || pat_len == 0 || offset > buf_len || pat_len > buf_len - offset)
        return 0;
    return match_at(buf + offset, pattern, mask, pat_len);
}
