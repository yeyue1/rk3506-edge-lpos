/* SPDX-License-Identifier: MIT */
/*
 * Zero-stdio-bloat CRC16-CCITT frame codec for Cortex-M0 (32KB SRAM).
 */
#include "sentinel.h"
#include <string.h>

char *fmt_str(char *p, const char *s)
{
    while (*s) {
        *p++ = *s++;
    }
    *p = '\0';
    return p;
}

char *fmt_u32(char *p, uint32_t v)
{
    char tmp[12];
    int i = 0;

    if (v == 0U) {
        *p++ = '0';
        *p = '\0';
        return p;
    }
    while (v > 0U && i < 11) {
        tmp[i++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    while (i > 0) {
        *p++ = tmp[--i];
    }
    *p = '\0';
    return p;
}

char *fmt_i32(char *p, int32_t v)
{
    if (v < 0) {
        *p++ = '-';
        return fmt_u32(p, (uint32_t)(-v));
    }
    return fmt_u32(p, (uint32_t)v);
}

char *fmt_hex16(char *p, uint16_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    *p++ = hex[(v >> 12) & 0xFU];
    *p++ = hex[(v >> 8) & 0xFU];
    *p++ = hex[(v >> 4) & 0xFU];
    *p++ = hex[v & 0xFU];
    *p = '\0';
    return p;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

uint32_t parse_u32_str(const char *s, const char **endp)
{
    uint32_t v = 0;
    int digits = 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9' && digits < 10) {
        uint32_t d = (uint32_t)(*s - '0');
        if (v > (0xFFFFFFFFU - d) / 10U) {
            /* Saturate on overflow; consume remaining digits so endp lands past number */
            v = 0xFFFFFFFFU;
            s++;
            while (*s >= '0' && *s <= '9') {
                s++;
            }
            break;
        }
        v = v * 10U + d;
        s++;
        digits++;
    }
    if (endp) *endp = s;
    return v;
}

int32_t parse_i32_str(const char *s, const char **endp)
{
    int neg = 0;
    uint32_t u;
    while (*s == ' ') s++;
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    u = parse_u32_str(s, endp);
    if (neg) {
        if (u >= 0x80000000U) {
            return (int32_t)0x80000000U; /* INT32_MIN, saturated */
        }
        return -(int32_t)u;
    }
    return (u > 0x7FFFFFFFU) ? (int32_t)0x7FFFFFFFU : (int32_t)u;
}

/*
 * Verify incoming frame "$<BODY>*<XXXX>[\r\n]".
 * Returns 0 on valid CRC16 match, -1 on format error, -2 on CRC mismatch.
 */
int proto_verify_frame(const char *raw, char *body_out, size_t body_cap)
{
    const char *start = strchr(raw, '$');
    const char *star;
    size_t blen;
    int n0, n1, n2, n3;
    uint16_t rx_crc, calc_crc;

    if (!start) {
        return -1;
    }
    start++;
    star = strchr(start, '*');
    if (!star) {
        return -1;
    }
    blen = (size_t)(star - start);
    if (blen == 0U || blen >= body_cap) {
        return -1;
    }
    n0 = hex_nibble(star[1]);
    n1 = hex_nibble(star[2]);
    n2 = hex_nibble(star[3]);
    n3 = hex_nibble(star[4]);
    if (n0 < 0 || n1 < 0 || n2 < 0 || n3 < 0) {
        return -1;
    }
    rx_crc = (uint16_t)((n0 << 12) | (n1 << 8) | (n2 << 4) | n3);
    calc_crc = lpos_crc16_ccitt((const uint8_t *)start, blen);
    if (rx_crc != calc_crc) {
        return -2;
    }
    memcpy(body_out, start, blen);
    body_out[blen] = '\0';
    return 0;
}

/*
 * Wrap body into "$<BODY>*<CRC16>\n". Returns total length or 0 if buffer too small.
 */
size_t proto_wrap_frame(char *out, size_t out_cap, const char *body)
{
    size_t blen = strlen(body);
    uint16_t crc;
    char *p;

    if (blen + 8U > out_cap) {
        return 0U;
    }
    crc = lpos_crc16_ccitt((const uint8_t *)body, blen);
    p = out;
    *p++ = '$';
    memcpy(p, body, blen);
    p += blen;
    *p++ = '*';
    p = fmt_hex16(p, crc);
    *p++ = '\n';
    *p = '\0';
    return (size_t)(p - out);
}
