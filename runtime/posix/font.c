/* TrueType-Umrisse mit genauer Flaechendeckung, siehe font.h. */
#include "font.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Font {
    uint8_t *d;
    size_t n;
    uint32_t cmap, glyf, loca, hmtx;
    int cmap_fmt, loca_long, glyphs, hmetrics, em, asc, desc;
};

static int u16(const Font *f, size_t o) { return o + 2 <= f->n ? f->d[o] << 8 | f->d[o + 1] : 0; }
static int s16(const Font *f, size_t o) { return (int16_t)u16(f, o); }
static uint32_t u32(const Font *f, size_t o) { return (uint32_t)u16(f, o) << 16 | (uint32_t)u16(f, o + 2); }

static uint32_t table(const Font *f, uint32_t base, const char *tag)
{
    int i, n = u16(f, base + 4);
    for (i = 0; i < n; i++) {
        size_t e = base + 12 + (size_t)i * 16;
        if (e + 16 <= f->n && memcmp(f->d + e, tag, 4) == 0) return u32(f, e + 8);
    }
    return 0;
}

static int parse(Font *f)
{
    uint32_t base = f->n > 16 && memcmp(f->d, "ttcf", 4) == 0 ? u32(f, 12) : 0;
    uint32_t cmap = table(f, base, "cmap"), head = table(f, base, "head"), hhea = table(f, base, "hhea");
    uint32_t maxp = table(f, base, "maxp"), os2 = table(f, base, "OS/2");
    int i, n;
    f->glyf = table(f, base, "glyf");
    f->loca = table(f, base, "loca");
    f->hmtx = table(f, base, "hmtx");
    if (!cmap || !head || !hhea || !maxp || !f->glyf || !f->loca || !f->hmtx) return 0;
    f->em = u16(f, head + 18);
    f->loca_long = u16(f, head + 50);
    f->hmetrics = u16(f, hhea + 34);
    f->glyphs = u16(f, maxp + 4);
    f->asc = os2 ? u16(f, os2 + 74) : s16(f, hhea + 4);
    f->desc = os2 ? u16(f, os2 + 76) : -s16(f, hhea + 6);
    n = u16(f, cmap + 2);
    for (i = 0; i < n; i++) {
        uint32_t o = cmap + u32(f, cmap + 4 + (size_t)i * 8 + 4);
        int fmt = u16(f, o);
        if ((fmt == 4 && f->cmap_fmt != 12) || fmt == 12) { f->cmap = o; f->cmap_fmt = fmt; }
    }
    return f->cmap && f->em > 0 && f->hmetrics > 0;
}

static int glyph(const Font *f, uint32_t c)
{
    if (f->cmap_fmt == 12) {
        uint32_t n = u32(f, f->cmap + 12), i;
        for (i = 0; i < n && i < 65536u; i++) {
            size_t g = f->cmap + 16 + (size_t)i * 12;
            if (c >= u32(f, g) && c <= u32(f, g + 4)) return (int)(u32(f, g + 8) + c - u32(f, g));
        }
        return 0;
    } else {
        int n = u16(f, f->cmap + 6) / 2, i;
        size_t end = f->cmap + 14, start = end + (size_t)n * 2 + 2, delta = start + (size_t)n * 2, ro = delta + (size_t)n * 2;
        if (c > 0xFFFF) return 0;
        for (i = 0; i < n; i++) {
            size_t k = (size_t)i * 2;
            int r, g;
            if ((int)c > u16(f, end + k)) continue;
            if ((int)c < u16(f, start + k)) return 0;
            r = u16(f, ro + k);
            if (!r) return (int)(c + (uint32_t)u16(f, delta + k)) & 0xFFFF;
            g = u16(f, ro + k + (size_t)r + (c - (uint32_t)u16(f, start + k)) * 2);
            return g ? (g + u16(f, delta + k)) & 0xFFFF : 0;
        }
        return 0;
    }
}

static int advance(const Font *f, int g)
{
    return u16(f, f->hmtx + (size_t)(g < f->hmetrics ? g : f->hmetrics - 1) * 4);
}

/* ---- Flaechen: jede Kante traegt ihren Anteil in die Pixel ihrer Zeilen ein,
 * die Summe von links ergibt die Deckkraft. ---- */
typedef struct { float *a; int w, h; } Cover;

static void line(Cover *c, float x0, float y0, float x1, float y1)
{
    float dir = 1.0f, dxdy, x;
    int y;
    if (y0 == y1) return;
    if (y0 > y1) { float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; dir = -1.0f; }
    if (y1 <= 0.0f || y0 >= (float)c->h) return;
    dxdy = (x1 - x0) / (y1 - y0);
    x = x0;
    if (y0 < 0.0f) { x -= y0 * dxdy; y0 = 0.0f; }
    for (y = (int)y0; y < c->h && (float)y < y1; y++) {
        float *row = c->a + (size_t)y * (size_t)(c->w + 2);
        float ya = y0 > (float)y ? y0 : (float)y, yb = y1 < (float)(y + 1) ? y1 : (float)(y + 1);
        float dy = yb - ya, xn = x + dxdy * dy, d = dy * dir;
        float l = x < xn ? x : xn, r = x < xn ? xn : x;
        int li, ri, i;
        if (l < 0.0f) l = 0.0f;
        if (r < 0.0f) r = 0.0f;
        if (l > (float)c->w) l = (float)c->w;
        if (r > (float)c->w) r = (float)c->w;
        li = (int)l;
        ri = (int)ceilf(r);
        if (ri <= li + 1) {
            float m = 0.5f * (l + r) - (float)li;
            row[li] += d * (1.0f - m);
            row[li + 1] += d * m;
        } else {
            float s = 1.0f / (r - l), prev = 0.0f;
            for (i = li; i < ri; i++) {     /* Anteil rechts der Kante, je Pixel */
                float p = (float)(i + 1) - l, q = p < r - l ? p : r - l;
                float cum = 0.5f * q * q * s + (p - q), a = d * (cum - prev);
                row[i] += a;                /* row haelt Zuwaechse */
                row[i + 1] -= a;
                prev = cum;
            }
            row[ri] += d;
        }
        x = xn;
    }
}

static void curve(Cover *c, float x0, float y0, float x1, float y1, float x2, float y2)
{
    float e = fabsf(x0 - 2 * x1 + x2) + fabsf(y0 - 2 * y1 + y2), px = x0, py = y0;
    int n = 1 + (int)sqrtf(e * 2.0f), i;
    for (i = 1; i <= n; i++) {
        float t = (float)i / (float)n, u = 1.0f - t;
        float x = u * u * x0 + 2 * u * t * x1 + t * t * x2, y = u * u * y0 + 2 * u * t * y1 + t * t * y2;
        line(c, px, py, x, y);
        px = x; py = y;
    }
}

/* m: Abbildung Schrifteinheiten -> Pixel (a b c d e f) */
static void outline(const Font *f, int g, const float *m, Cover *c, int depth)
{
    size_t lo = f->loca + (size_t)g * (f->loca_long ? 4 : 2), o, end;
    uint32_t a, b;
    int nc;
    if (g < 0 || g >= f->glyphs || depth > 5) return;
    a = f->loca_long ? u32(f, lo) : (uint32_t)u16(f, lo) * 2;
    b = f->loca_long ? u32(f, lo + 4) : (uint32_t)u16(f, lo + 2) * 2;
    if (b <= a) return;
    o = f->glyf + a;
    end = f->glyf + b < f->n ? f->glyf + b : f->n;
    nc = s16(f, o);
    if (nc < 0) {
        int fl;
        o += 10;
        do {
            float k[6] = { 1, 0, 0, 1, 0, 0 }, r[6];
            int sub;
            if (o + 6 > end) return;
            fl = u16(f, o);
            sub = u16(f, o + 2);
            o += 4;
            if (fl & 1) { k[4] = (float)s16(f, o); k[5] = (float)s16(f, o + 2); o += 4; }
            else { k[4] = (float)(int8_t)f->d[o]; k[5] = (float)(int8_t)f->d[o + 1]; o += 2; }
            if (!(fl & 2)) k[4] = k[5] = 0;
            if (fl & 8) { k[0] = k[3] = (float)s16(f, o) / 16384.0f; o += 2; }
            else if (fl & 0x40) { k[0] = (float)s16(f, o) / 16384.0f; k[3] = (float)s16(f, o + 2) / 16384.0f; o += 4; }
            else if (fl & 0x80) {
                int i;
                for (i = 0; i < 4; i++) k[i] = (float)s16(f, o + (size_t)i * 2) / 16384.0f;
                o += 8;
            }
            r[0] = m[0] * k[0] + m[2] * k[1]; r[1] = m[1] * k[0] + m[3] * k[1];
            r[2] = m[0] * k[2] + m[2] * k[3]; r[3] = m[1] * k[2] + m[3] * k[3];
            r[4] = m[0] * k[4] + m[2] * k[5] + m[4]; r[5] = m[1] * k[4] + m[3] * k[5] + m[5];
            outline(f, sub, r, c, depth + 1);
        } while (fl & 0x20);
        return;
    }
    if (nc > 0) {
        int np = u16(f, o + 10 + (size_t)(nc - 1) * 2) + 1, i, j, first = 0;
        size_t p = o + 10 + (size_t)nc * 2, ends = o + 10;
        uint8_t *fl = (uint8_t *)malloc((size_t)np);
        float *xy = (float *)malloc((size_t)np * 2 * sizeof(float));
        int v = 0;
        if (!fl || !xy) goto out;
        p += 2 + (size_t)u16(f, p);
        for (i = 0; i < np;) {
            int k, rpt = 0;
            if (p >= end) goto out;
            k = f->d[p++];
            if (k & 8) { if (p >= end) goto out; rpt = f->d[p++]; }
            for (j = 0; j <= rpt && i < np; j++) fl[i++] = (uint8_t)k;
        }
        for (j = 0; j < 2; j++) {
            int sh = j ? 4 : 2, sm = j ? 32 : 16;
            for (i = 0, v = 0; i < np; i++) {
                if (fl[i] & sh) { if (p >= end) goto out; v += (fl[i] & sm) ? f->d[p] : -f->d[p]; p++; }
                else if (!(fl[i] & sm)) { v += s16(f, p); p += 2; }
                xy[i * 2 + j] = (float)v;
            }
        }
        for (i = 0; i < np; i++) {
            float x = xy[i * 2], y = xy[i * 2 + 1];
            xy[i * 2] = m[0] * x + m[2] * y + m[4];
            xy[i * 2 + 1] = m[1] * x + m[3] * y + m[5];
        }
        for (i = 0; i < nc; i++) {
            int last = u16(f, ends + (size_t)i * 2), n = last - first + 1, k;
            float sx, sy, px, py, cx = 0, cy = 0;
            int have = 0;
            if (n < 2 || last >= np) { first = last + 1; continue; }
#define P(q) (first + (q) % n)
            if (fl[P(0)] & 1) { sx = xy[P(0) * 2]; sy = xy[P(0) * 2 + 1]; k = 1; }
            else if (fl[P(n - 1)] & 1) { sx = xy[P(n - 1) * 2]; sy = xy[P(n - 1) * 2 + 1]; k = 0; n--; }
            else { sx = (xy[P(0) * 2] + xy[P(n - 1) * 2]) / 2; sy = (xy[P(0) * 2 + 1] + xy[P(n - 1) * 2 + 1]) / 2; k = 0; }
            px = sx; py = sy;
            for (; k < n; k++) {
                float x = xy[(first + k) * 2], y = xy[(first + k) * 2 + 1];
                if (fl[first + k] & 1) {
                    if (have) curve(c, px, py, cx, cy, x, y); else line(c, px, py, x, y);
                    have = 0; px = x; py = y;
                } else {
                    if (have) {
                        float mx = (cx + x) / 2, my = (cy + y) / 2;
                        curve(c, px, py, cx, cy, mx, my);
                        px = mx; py = my;
                    }
                    cx = x; cy = y; have = 1;
                }
            }
            if (have) curve(c, px, py, cx, cy, sx, sy); else line(c, px, py, sx, sy);
#undef P
            first = last + 1;
        }
out:
        free(fl);
        free(xy);
    }
}

/* ---- Schnittstelle ---- */
static Font *load(const char *path)
{
    FILE *fp = fopen(path, "rb");
    Font *f;
    long n;
    if (!fp) return NULL;
    f = (Font *)calloc(1, sizeof(*f));
    if (f && fseek(fp, 0, SEEK_END) == 0 && (n = ftell(fp)) > 0 && n < (64l << 20) &&
        fseek(fp, 0, SEEK_SET) == 0 && (f->d = (uint8_t *)malloc((size_t)n)) != NULL) {
        f->n = fread(f->d, 1, (size_t)n, fp);
        if (f->n == (size_t)n && parse(f)) { fclose(fp); return f; }
    }
    fclose(fp);
    if (f) free(f->d);
    free(f);
    return NULL;
}

Font *font_open(const char *family, int bold)
{
    static const char *const known[] = {
#if defined(__APPLE__)
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf", "/System/Library/Fonts/Supplemental/Arial.ttf",
#endif
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf", "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/TTF/Vera.ttf"
    };
    char cmd[256], path[1024] = "", name[64];
    size_t i, k = 0;
    FILE *p;
    Font *f;
    for (i = 0; family && family[i] && k + 1 < sizeof(name); i++) {     /* geht an eine Shell */
        char c = family[i];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == ' ') name[k++] = c;
    }
    name[k] = 0;
    snprintf(cmd, sizeof(cmd), "fc-match -f '%%{file}' '%s,sans-serif:%s:fontformat=TrueType' 2>/dev/null",
             name[0] ? name : "sans-serif", bold ? "bold" : "regular");
    p = popen(cmd, "r");
    if (p) {
        if (fgets(path, sizeof(path), p) != NULL) path[strcspn(path, "\n")] = 0;
        pclose(p);
    }
    f = path[0] ? load(path) : NULL;
    for (i = 0; !f && i < sizeof(known) / sizeof(known[0]); i++) f = load(known[i]);
    if (!f) printf("[schrift] keine TrueType-Schrift gefunden\n");
    return f;
}

/* Wie GDI: die Hoehe zaehlt Ober- und Unterlaenge, px ist die Geviertgroesse. */
float font_height(const Font *f, float px) { return px * (float)(f->asc + f->desc) / (float)f->em; }

float font_width(const Font *f, float px, const wchar_t *s)
{
    float w = 0.0f;
    for (; *s; s++) w += (float)advance(f, glyph(f, (uint32_t)*s));
    return w * px / (float)f->em;
}

void font_draw(const Font *f, float px, const wchar_t *s, float x, float top, uint8_t *out, int w, int h)
{
    float k = px / (float)f->em, base = top + (float)f->asc * k;
    Cover c;
    int i, j;
    c.w = w;
    c.h = h;
    c.a = (float *)calloc((size_t)(w + 2) * (size_t)h, sizeof(float));
    if (!c.a) return;
    for (; *s; s++) {
        int g = glyph(f, (uint32_t)*s);
        float m[6] = { k, 0, 0, -k, x, base };
        outline(f, g, m, &c, 0);
        x += (float)advance(f, g) * k;
    }
    for (j = 0; j < h; j++) {
        float sum = 0.0f;
        for (i = 0; i < w; i++) {
            int v, o = out[(size_t)j * (size_t)w + (size_t)i];
            sum += c.a[(size_t)j * (size_t)(w + 2) + (size_t)i];
            v = (int)(fabsf(sum) * 255.0f + 0.5f);
            v = (v > 255 ? 255 : v) + o;
            out[(size_t)j * (size_t)w + (size_t)i] = (uint8_t)(v > 255 ? 255 : v);
        }
    }
    free(c.a);
}
