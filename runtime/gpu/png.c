/* PNG lesen, siehe png.h. Inflate nach RFC 1951, Filter nach der
 * PNG-Spezifikation (W3C, Abschnitt 9). */
#include <stdlib.h>
#include <string.h>
#include "png.h"

#define PNG_MAX 16384u                  /* groesste Kantenlaenge */
#define FAST 10                         /* Bits der schnellen Tabelle */

typedef struct {
    const uint8_t *p, *end;
    uint64_t bits;
    int have, over;                     /* over: hinter dem Ende gelesen */
} In;

typedef struct {
    uint16_t fast[1 << FAST];           /* Symbol << 4 | Laenge, 0 = lang */
    uint16_t count[16], sym[288];
} Huff;

static void need(In *s, int n)
{
    while (s->have < n) {
        uint64_t b = 0;
        if (s->p < s->end) b = *s->p++;
        else s->over++;
        s->bits |= b << s->have;
        s->have += 8;
    }
}

static uint32_t take(In *s, int n)
{
    uint32_t v;
    if (n == 0) return 0;
    need(s, n);
    v = (uint32_t)(s->bits & ((1ull << n) - 1ull));
    s->bits >>= n;
    s->have -= n;
    return v;
}

static int huff_make(Huff *h, const uint8_t *len, int n)
{
    uint16_t offs[16], next[16];
    int i, left = 1, code = 0;
    memset(h, 0, sizeof(*h));
    for (i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    for (i = 1; i < 16; i++) {
        left = left * 2 - h->count[i];
        if (left < 0) return 0;         /* mehr Codes als Platz */
    }
    offs[1] = 0;
    for (i = 1; i < 15; i++) offs[i + 1] = (uint16_t)(offs[i] + h->count[i]);
    for (i = 1; i < 16; i++) { code = (code + (i > 1 ? h->count[i - 1] : 0)) << 1; next[i] = (uint16_t)code; }
    for (i = 0; i < n; i++) {
        int l = len[i], c, r = 0, k;
        if (l == 0) continue;
        h->sym[offs[l]++] = (uint16_t)i;
        c = next[l]++;
        if (l > FAST) continue;
        for (k = 0; k < l; k++) r |= ((c >> k) & 1) << (l - 1 - k);
        for (k = r; k < 1 << FAST; k += 1 << l) h->fast[k] = (uint16_t)(i << 4 | l);
    }
    return 1;
}

static int huff_get(In *s, const Huff *h)
{
    int l, code = 0, first = 0, index = 0;
    uint16_t f;
    need(s, 15);
    f = h->fast[s->bits & ((1u << FAST) - 1u)];
    if (f) {
        s->bits >>= f & 15;
        s->have -= f & 15;
        return f >> 4;
    }
    for (l = 1; l < 16; l++) {
        code |= (int)((s->bits >> (l - 1)) & 1u);
        if (code - h->count[l] < first) {
            s->bits >>= l;
            s->have -= l;
            return h->sym[index + (code - first)];
        }
        index += h->count[l];
        first = (first + h->count[l]) << 1;
        code <<= 1;
    }
    return -1;
}

/* Fuellt genau n Bytes; 0 bei Fehlern. */
static int inflate(In *s, uint8_t *out, size_t n)
{
    static const uint16_t lb[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
    static const uint8_t le[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
    static const uint16_t db[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
    static const uint8_t de[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
    static const uint8_t order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
    Huff *lit = (Huff *)malloc(2 * sizeof(Huff)), *dist = lit + 1;
    size_t at = 0;
    int last = 0, ok = 0;
    if (!lit) return 0;
    while (!last) {
        int type;
        last = (int)take(s, 1);
        type = (int)take(s, 2);
        if (s->over > 8) goto out;
        if (type == 0) {
            uint32_t len, inv;
            take(s, s->have & 7);
            len = take(s, 16);
            inv = take(s, 16);
            if ((len ^ inv) != 0xFFFFu || len > n - at) goto out;
            while (len && s->have >= 8) { out[at++] = (uint8_t)take(s, 8); len--; }
            if ((size_t)(s->end - s->p) < len) goto out;
            memcpy(out + at, s->p, len);
            s->p += len;
            at += len;
            continue;
        }
        if (type == 1) {
            uint8_t len[288];
            memset(len, 8, 144);
            memset(len + 144, 9, 112);
            memset(len + 256, 7, 24);
            memset(len + 280, 8, 8);
            huff_make(lit, len, 288);
            memset(len, 5, 30);
            huff_make(dist, len, 30);
        } else if (type == 2) {
            uint8_t len[320];
            int nl = (int)take(s, 5) + 257, nd = (int)take(s, 5) + 1, nc = (int)take(s, 4) + 4, i;
            if (nl > 286 || nd > 30) goto out;
            memset(len, 0, sizeof(len));
            for (i = 0; i < nc; i++) len[order[i]] = (uint8_t)take(s, 3);
            if (!huff_make(lit, len, 19)) goto out;
            for (i = 0; i < nl + nd; ) {
                int c = huff_get(s, lit), rep, v = 0;
                if (c < 0 || s->over > 8) goto out;
                if (c < 16) { len[i++] = (uint8_t)c; continue; }
                if (c == 16) {
                    if (i == 0) goto out;
                    v = len[i - 1];
                    rep = 3 + (int)take(s, 2);
                } else rep = c == 17 ? 3 + (int)take(s, 3) : 11 + (int)take(s, 7);
                if (i + rep > nl + nd) goto out;
                while (rep--) len[i++] = (uint8_t)v;
            }
            if (!huff_make(dist, len + nl, nd) || !huff_make(lit, len, nl)) goto out;
        } else goto out;
        for (;;) {
            int c = huff_get(s, lit);
            size_t len, d;
            if (c < 0 || s->over > 8) goto out;
            if (c < 256) {
                if (at >= n) goto out;
                out[at++] = (uint8_t)c;
                continue;
            }
            if (c == 256) break;
            if (c > 285) goto out;
            len = lb[c - 257] + take(s, le[c - 257]);
            c = huff_get(s, dist);
            if (c < 0 || c > 29) goto out;
            d = db[c] + take(s, de[c]);
            if (d > at || len > n - at) goto out;
            if (d >= len) memcpy(out + at, out + at - d, len), at += len;
            else for (; len; len--, at++) out[at] = out[at - d];
        }
    }
    ok = at == n;
out:
    free(lit);
    return ok;
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

int png_size(const uint8_t *d, size_t n, uint32_t *w, uint32_t *h)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    if (n < 33 || memcmp(d, sig, 8) != 0 || memcmp(d + 12, "IHDR", 4) != 0) return 0;
    *w = be32(d + 16);
    *h = be32(d + 20);
    return *w > 0 && *h > 0 && *w <= PNG_MAX && *h <= PNG_MAX;
}

static int unfilter(uint8_t *p, size_t row, uint32_t h, int bpp)
{
    uint8_t *up = NULL;
    uint32_t y;
    size_t i, b = (size_t)bpp;
    for (y = 0; y < h; y++, p += row + 1) {
        uint8_t *c = p + 1;
        switch (p[0]) {
        case 0: break;
        case 1: for (i = b; i < row; i++) c[i] = (uint8_t)(c[i] + c[i - b]); break;
        case 2: if (up) for (i = 0; i < row; i++) c[i] = (uint8_t)(c[i] + up[i]); break;
        case 3:
            for (i = 0; i < row; i++)
                c[i] = (uint8_t)(c[i] + (((i >= b ? c[i - b] : 0) + (up ? up[i] : 0)) >> 1));
            break;
        case 4:
            for (i = 0; i < row; i++) {
                int l = i >= b ? c[i - b] : 0, u = up ? up[i] : 0, q = i >= b && up ? up[i - b] : 0;
                int pl = abs(u - q), pu = abs(l - q), pq = abs(l + u - 2 * q);
                c[i] = (uint8_t)(c[i] + (pl <= pu && pl <= pq ? l : pu <= pq ? u : q));
            }
            break;
        default: return 0;
        }
        up = c;
    }
    return 1;
}

uint8_t *png_decode(const uint8_t *d, size_t n, uint32_t *w, uint32_t *h)
{
    static const uint8_t chans[7] = { 1, 0, 3, 1, 2, 0, 4 };
    uint8_t pal[256][4], *z = NULL, *raw = NULL, *out = NULL;
    const uint8_t *key = NULL;
    size_t at, zn = 0, row;
    uint32_t x, y;
    int depth, type, ch, by, npal = 0, ok = 0;
    In s;
    if (!png_size(d, n, w, h)) return NULL;
    depth = d[24];
    type = d[25];
    if (type > 6 || (ch = chans[type]) == 0 || (depth != 8 && (depth != 16 || type == 3)) ||
        d[26] || d[27] || d[28])
        return NULL;
    by = depth / 8;
    memset(pal, 0, sizeof(pal));
    for (x = 0; x < 256; x++) pal[x][3] = 255;
    if ((z = (uint8_t *)malloc(n)) == NULL) return NULL;
    for (at = 33; n - at >= 12; ) {
        size_t len = be32(d + at);
        const uint8_t *t = d + at + 4, *c = d + at + 8;
        if (len > n - at - 12) goto out;
        if (memcmp(t, "IDAT", 4) == 0) { memcpy(z + zn, c, len); zn += len; }
        else if (memcmp(t, "PLTE", 4) == 0) {
            npal = (int)(len / 3 > 256 ? 256 : len / 3);
            for (x = 0; x < (uint32_t)npal; x++) memcpy(pal[x], c + x * 3, 3);
        } else if (memcmp(t, "tRNS", 4) == 0) {
            if (type == 3) for (x = 0; x < len && x < 256; x++) pal[x][3] = c[x];
            else if ((type == 0 && len >= 2) || (type == 2 && len >= 6)) key = c;
        } else if (memcmp(t, "IEND", 4) == 0) break;
        at += len + 12;
    }
    if (zn < 6 || (z[0] & 15) != 8 || (z[1] & 0x20) || (type == 3 && npal == 0)) goto out;
    row = (size_t)*w * (size_t)(ch * by);
    raw = (uint8_t *)malloc((row + 1) * *h);
    out = (uint8_t *)malloc((size_t)*w * *h * 4u);
    if (!raw || !out) goto out;
    memset(&s, 0, sizeof(s));
    s.p = z + 2;
    s.end = z + zn;
    if (!inflate(&s, raw, (row + 1) * *h) || !unfilter(raw, row, *h, ch * by)) goto out;
    for (y = 0; y < *h; y++) {
        const uint8_t *c = raw + (row + 1) * y + 1;
        uint8_t *o = out + (size_t)*w * y * 4u;
        for (x = 0; x < *w; x++, c += ch * by, o += 4) {
            if (type == 3) { memcpy(o, pal[c[0]], 4); continue; }
            o[0] = c[0];
            o[1] = ch > 2 ? c[by] : c[0];
            o[2] = ch > 2 ? c[2 * by] : c[0];
            o[3] = ch == 4 ? c[3 * by] : ch == 2 ? c[by] : 255;
            if (key) {
                int k, same = 1;
                for (k = 0; k < ch; k++)
                    same &= key[2 * k + 1] == c[k * by + by - 1] && (by == 1 || key[2 * k] == c[k * by]);
                if (same) o[3] = 0;
            }
        }
    }
    ok = 1;
out:
    free(z);
    free(raw);
    if (!ok) { free(out); out = NULL; }
    return out;
}
