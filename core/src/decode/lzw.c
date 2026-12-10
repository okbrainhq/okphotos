/*
 * lzw.c - the two simple TIFF codecs (WP-A8b): LZW and PackBits. From TIFF Revision 6.0
 * (Adobe, 1992), section 13 (LZW compression) and section 9 (PackBits compression).
 *
 * LZW: codes are written most-significant bit first, 9 bits wide at the start. Code 256 clears
 * the table, 257 ends the data, new strings are numbered from 258. The width grows to 10, 11
 * and 12 bits one code *before* the table needs it (when the next free code is 511, 1023 and
 * 2047: the "early change" every TIFF writer since 6.0 uses). A full table (4096 entries)
 * without a clear code stops growing. Strings are kept as (prefix code, last byte, length), and
 * written back to front straight into the output, so nothing is allocated.
 *
 * The pre-6.0 variant (LSB first, as libtiff's "compat" mode reads) starts with the bytes
 * 0x00 0x01: it is rejected rather than misread.
 */
#include "decode/tiffrgb.h"

#include <string.h>

#define LZW_CLEAR 256
#define LZW_EOI   257
#define LZW_FIRST 258
#define LZW_MAX   4096

int okp__lzw_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, size_t *out_len)
{
    uint16_t prefix[LZW_MAX];
    uint8_t  suffix[LZW_MAX], first[LZW_MAX];
    uint16_t length[LZW_MAX];
    *out_len = 0;
    if (n >= 2 && src[0] == 0 && (src[1] & 1)) return -1; /* old-style (LSB-first) LZW */
    for (unsigned i = 0; i < 256; i++) {
        prefix[i] = 0;
        suffix[i] = first[i] = (uint8_t)i;
        length[i] = 1;
    }
    size_t pos = 0, bitpos = 0, nbits = n * 8;
    unsigned width = 9, next = LZW_FIRST;
    int prev = -1;
    for (;;) {
        if (bitpos + width > nbits) break; /* end of the data without EOI: tolerated */
        unsigned code = 0;
        for (unsigned k = 0; k < width; k++, bitpos++)
            code = (code << 1) | ((src[bitpos >> 3] >> (7 - (bitpos & 7))) & 1u);
        if (code == LZW_EOI) break;
        if (code == LZW_CLEAR) {
            width = 9;
            next = LZW_FIRST;
            prev = -1;
            continue;
        }
        unsigned str;
        uint8_t  head;
        if (code < next && (code < 256 || code >= LZW_FIRST)) {
            str = code;
            head = first[code];
        } else if (code == next && prev >= 0) {
            str = (unsigned)prev; /* KwKwK: the previous string plus its own first byte */
            head = first[prev];
        } else {
            *out_len = pos;
            return -1;
        }
        /* Write the string (back to front), then the extra byte of the KwKwK case. */
        size_t len = length[str];
        size_t end = pos + len;
        for (unsigned c = str;; c = prefix[c]) {
            size_t at = pos + length[c] - 1;
            if (at < cap) dst[at] = suffix[c];
            if (length[c] == 1) break;
        }
        if (code == next) {
            if (end < cap) dst[end] = head;
            end++;
        }
        pos = end;
        if (prev >= 0 && next < LZW_MAX) {
            prefix[next] = (uint16_t)prev;
            suffix[next] = head;
            first[next] = first[prev];
            length[next] = (uint16_t)(length[prev] + 1);
            next++;
        }
        prev = (int)code;
        if (next + 1 >= (1u << width) && width < 12) width++;
        if (pos >= cap) break;
    }
    *out_len = pos < cap ? pos : cap;
    return 0;
}

int okp__packbits_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, size_t *out_len)
{
    size_t i = 0, o = 0;
    while (i < n && o < cap) {
        int c = (int)(int8_t)src[i++];
        if (c >= 0) {
            size_t k = (size_t)c + 1;
            if (k > n - i) k = n - i; /* a literal run cut by the end of the data */
            if (k > cap - o) k = cap - o;
            memcpy(dst + o, src + i, k);
            i += (size_t)c + 1;
            o += k;
        } else if (c != -128) {
            if (i >= n) break;
            size_t k = (size_t)(1 - c);
            if (k > cap - o) k = cap - o;
            memset(dst + o, src[i++], k);
            o += k;
        }
    }
    *out_len = o;
    return 0;
}
