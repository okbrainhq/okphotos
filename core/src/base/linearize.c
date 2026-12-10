/*
 * linearize.c - stage 2: from stored CFA codes to linear light (WP-A4).
 *
 *   linear = (T[code] - black) / (white - black)
 *
 * T is the DNG LinearizationTable when the file has one (DNG 1.4, chapter 4: the table maps
 * stored values to linear ones, and codes past its end take the last entry); the decoders
 * leave it to this stage. Sony ARW2 codes arrive already expanded through the Sony tone curve
 * (decode/arw2_lossy.c). black is per CFA position, plus the optional per-column and per-row
 * deltas of DNG (BlackLevelDeltaH / V); white is one level (profile.h: okp__levels).
 *
 * Nothing is clamped. A site below its black level stays negative, so that the noise around
 * black keeps a zero mean through binning and demosaicing; a site above the white level
 * (ARW2 codes can be) stays above 1.0 and is dealt with by the highlight rule of stage 3.
 */
#include "base/fp_exact.h"

#include "base/base.h"

void okp__k_linearize(const uint16_t *restrict raw, float *restrict out, size_t n, const okp__lin_row *row)
{
    const uint32_t p0 = row->x0 & 1u;
    const float b0 = row->black[p0] + row->delta_v, b1 = row->black[p0 ^ 1u] + row->delta_v;
    const float s0 = row->scale[p0], s1 = row->scale[p0 ^ 1u];
    const uint16_t *restrict table = row->table;
    const float *restrict dh = row->delta_h;

    if (!table && !dh) { /* the common case: every v1 body */
        size_t i = 0;
        for (; i + 1 < n; i += 2) {
            out[i] = ((float)raw[i] - b0) * s0;
            out[i + 1] = ((float)raw[i + 1] - b1) * s1;
        }
        if (i < n) out[i] = ((float)raw[i] - b0) * s0;
        return;
    }
    const uint32_t last = row->table_n ? row->table_n - 1 : 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = raw[i];
        if (table) v = table[v < last ? v : last];
        float x = (float)v - ((i & 1u) ? b1 : b0);
        if (dh) x -= dh[i];
        out[i] = x * ((i & 1u) ? s1 : s0);
    }
}

int64_t okp__mirror_index(int64_t i, int64_t lo, int64_t hi)
{
    const int64_t n = hi - lo;
    if (n <= 1) return lo;
    const int64_t period = 2 * (n - 1);
    int64_t d = (i - lo) % period;
    if (d < 0) d += period;
    if (d >= n) d = period - d;
    return lo + d;
}
