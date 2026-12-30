/* Zeichenflaeche des Optionsmenues, siehe menu_paint.h. Nur Fenster-Thread. */
#include "menu_paint.h"
#include "menu_theme.h"

#include <windows.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include "font.h"
#endif

static uint8_t g_px[MP_W * MP_H * 4];

const uint8_t *mp_pixels(void) { return g_px; }

void mp_clear(void) { memset(g_px, 0, sizeof(g_px)); }

/* Farbe mit Deckkraft a (0..1) ueber den Bildpunkt legen. */
static void put(int x, int y, uint32_t rgb, float a)
{
    uint8_t *d;
    float da, oa;
    int i;
    if (x < 0 || y < 0 || x >= MP_W || y >= MP_H || a <= 0.0f) return;
    if (a > 1.0f) a = 1.0f;
    d = g_px + ((size_t)y * MP_W + (size_t)x) * 4;
    da = d[3] / 255.0f;
    oa = a + da * (1.0f - a);
    for (i = 0; i < 3; i++) {
        float s = (float)((rgb >> (16 - 8 * i)) & 255u);
        d[i] = (uint8_t)((s * a + d[i] * da * (1.0f - a)) / oa + 0.5f);
    }
    d[3] = (uint8_t)(oa * 255.0f + 0.5f);
}

/* 1 = dunkles Feld des Musters */
static int pattern_dark(int x, int y, int pattern, int cell)
{
    int u, v;
    switch (pattern) {
        case MT_PATTERN_DIAMONDS:
            u = (x + y) / cell;
            v = (x - y + 64 * cell) / cell;
            return ((u + v) & 1) == 0;
        case MT_PATTERN_SQUARES: return ((x / cell + y / cell) & 1) == 0;
        case MT_PATTERN_STRIPES: return ((x + y) / cell & 1) == 0;
        case MT_PATTERN_DOTS:           /* jede zweite Reihe versetzt */
            v = y / cell;
            u = (x + (v & 1) * cell / 2) % cell * 2 + 1 - cell;
            v = y % cell * 2 + 1 - cell;
            return (u * u + v * v) * 16 < cell * cell;
        default: return 0;
    }
}

void mp_backdrop(uint32_t top, uint32_t bottom, int pattern, float size, float mul)
{
    int x, y, i;
    int cell = (int)(size * MP_SCALE + 0.5f);
    if (cell < 2) cell = 2;
    for (y = 0; y < MP_H; y++) {
        float t = (float)y / (MP_H - 1);
        float c[3];
        for (i = 0; i < 3; i++)
            c[i] = (float)((top >> (16 - 8 * i)) & 255u) * (1.0f - t) +
                   (float)((bottom >> (16 - 8 * i)) & 255u) * t;
        for (x = 0; x < MP_W; x++) {
            uint8_t *d = g_px + ((size_t)y * MP_W + (size_t)x) * 4;
            float k = pattern_dark(x, y, pattern, cell) ? mul : 1.0f;
            for (i = 0; i < 3; i++) d[i] = (uint8_t)(c[i] * k + 0.5f);
            d[3] = 255;
        }
    }
}

/* Vorzeichenbehafteter Abstand zum abgerundeten Rechteck (Pixel). */
static float rr_dist(float px, float py, float x, float y, float w, float h, float r)
{
    float qx = fabsf(px - (x + w * 0.5f)) - (w * 0.5f - r);
    float qy = fabsf(py - (y + h * 0.5f)) - (h * 0.5f - r);
    float ax = qx > 0.0f ? qx : 0.0f, ay = qy > 0.0f ? qy : 0.0f;
    float in = qx > qy ? qx : qy;
    return sqrtf(ax * ax + ay * ay) + (in < 0.0f ? in : 0.0f) - r;
}

static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

static void rr_draw(float x, float y, float w, float h, float r, float t, uint32_t rgb, float alpha)
{
    int ix, iy, x0, y0, x1, y1;
    x *= MP_SCALE; y *= MP_SCALE; w *= MP_SCALE; h *= MP_SCALE; r *= MP_SCALE; t *= MP_SCALE;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;
    x0 = (int)floorf(x) - 1; y0 = (int)floorf(y) - 1;
    x1 = (int)ceilf(x + w) + 1; y1 = (int)ceilf(y + h) + 1;
    for (iy = y0; iy < y1; iy++)
        for (ix = x0; ix < x1; ix++) {
            float d = rr_dist(ix + 0.5f, iy + 0.5f, x, y, w, h, r);
            float a = clamp01(0.5f - d);
            if (t > 0.0f) a -= clamp01(0.5f - (d + t));
            put(ix, iy, rgb, a * alpha);
        }
}

void mp_box(float x, float y, float w, float h, float r, uint32_t rgb, float alpha)
{
    rr_draw(x, y, w, h, r, 0.0f, rgb, alpha);
}

void mp_frame(float x, float y, float w, float h, float r, float t, uint32_t rgb, float alpha)
{
    rr_draw(x, y, w, h, r, t, rgb, alpha);
}

void mp_arrow(float cx, float cy, float size, int dir, uint32_t rgb, float alpha)
{
    int ix, iy;
    float s = size * MP_SCALE;
    cx *= MP_SCALE; cy *= MP_SCALE;
    for (iy = (int)(cy - s) - 1; iy <= (int)(cy + s) + 1; iy++)
        for (ix = (int)(cx - s) - 1; ix <= (int)(cx + s) + 1; ix++) {
            /* u: 0 an der Grundseite, s an der Spitze */
            float u = (ix + 0.5f - cx) * (float)dir + s * 0.5f;
            float v = fabsf(iy + 0.5f - cy);
            float a = clamp01(u + 0.5f) * clamp01((s - u) * 0.8f - v + 0.5f);
            put(ix, iy, rgb, a * alpha);
        }
}

/* ---- Text: GDI schreibt weiss auf schwarz, die Helligkeit ist die
 * Deckkraft. ---- */
#define TB_W 1024
#define TB_H 96

static const wchar_t *g_face = L"Segoe UI";
static int g_weight = 700;

void mp_font(const wchar_t *name, int weight)
{
    g_face = name;
    g_weight = weight;
}

/* text_cover: s bei Schriftgroesse px (Pixel) als Deckkraft; Groesse in cx, cy. */
#ifdef _WIN32
static HDC g_tdc;
static uint32_t *g_tpx;
static struct { int px; HFONT f; } g_font[6];

static int text_init(void)
{
    BITMAPINFO bi;
    HBITMAP bm;
    if (g_tdc) return 1;
    g_tdc = CreateCompatibleDC(NULL);
    if (!g_tdc) return 0;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = TB_W;
    bi.bmiHeader.biHeight = -TB_H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bm = CreateDIBSection(g_tdc, &bi, DIB_RGB_COLORS, (void **)&g_tpx, NULL, 0);
    if (!bm) {
        DeleteDC(g_tdc);
        g_tdc = NULL;
        return 0;
    }
    SelectObject(g_tdc, bm);
    SetBkMode(g_tdc, TRANSPARENT);
    SetTextColor(g_tdc, RGB(255, 255, 255));
    return 1;
}

static HFONT font_for(int px)
{
    int i;
    for (i = 0; i < 6; i++) {
        if (g_font[i].f && g_font[i].px == px) return g_font[i].f;
        if (!g_font[i].f) {
            g_font[i].px = px;
            g_font[i].f = CreateFontW(-px, 0, 0, 0, g_weight, 0, 0, 0, DEFAULT_CHARSET,
                                      OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                      VARIABLE_PITCH | FF_SWISS, g_face);
            return g_font[i].f;
        }
    }
    return g_font[5].f;
}

static int text_cover(const wchar_t *s, int px, int *cx, int *cy)
{
    SIZE sz;
    int n = (int)wcslen(s);
    if (!text_init()) return 0;
    SelectObject(g_tdc, font_for(px));
    if (!GetTextExtentPoint32W(g_tdc, s, n, &sz)) return 0;
    *cx = sz.cx;
    *cy = sz.cy;
    memset(g_tpx, 0, (size_t)TB_W * TB_H * 4);
    TextOutW(g_tdc, 0, 0, s, n);
    GdiFlush();
    return 1;
}
#define COVER(i) ((g_tpx[i] >> 8) & 255u)
#else
static uint8_t g_cov[TB_W * TB_H];

static int text_cover(const wchar_t *s, int px, int *cx, int *cy)
{
    static Font *f;
    static int tried;
    if (!tried) {
        char name[64];
        size_t i;
        for (i = 0; i < 63 && g_face[i]; i++) name[i] = g_face[i] < 128 ? (char)g_face[i] : ' ';
        name[i] = 0;
        tried = 1;
        f = font_open(name, g_weight >= 600);
    }
    if (!f) return 0;
    *cx = (int)(font_width(f, (float)px, s) + 0.99f);
    *cy = (int)(font_height(f, (float)px) + 0.5f);
    memset(g_cov, 0, sizeof(g_cov));
    font_draw(f, (float)px, s, 0.0f, 0.0f, g_cov, TB_W, TB_H);
    return 1;
}
#define COVER(i) g_cov[i]
#endif

float mp_text(float x, float y, float px, int align, uint32_t rgb, float alpha, const wchar_t *s)
{
    int cx, cy, ix, iy, ox, oy;
    if (s[0] == 0 || !text_cover(s, (int)(px * MP_SCALE + 0.5f), &cx, &cy)) return 0.0f;
    if (cx > TB_W) cx = TB_W;
    if (cy > TB_H) cy = TB_H;
    ox = (int)(x * MP_SCALE + 0.5f);
    if (align == MP_CENTER) ox -= cx / 2;
    else if (align == MP_RIGHT) ox -= cx;
    oy = (int)(y * MP_SCALE + 0.5f) - cy / 2;
    for (iy = 0; iy < cy; iy++)
        for (ix = 0; ix < cx; ix++) {
            uint32_t v = COVER((size_t)iy * TB_W + (size_t)ix);
            if (v) put(ox + ix, oy + iy, rgb, alpha * (float)v / 255.0f);
        }
    return (float)cx / MP_SCALE;
}

void mp_blend_rgb(uint8_t *rgb, int cw, int ch, int dx, int dy)
{
    int x, y, i, j, k;
    for (y = 0; y < MP_ROWS; y++)
        for (x = 0; x < MP_COLS; x++) {
            unsigned a = 0, c[3] = { 0, 0, 0 };
            uint8_t *d;
            int tx = dx + x, ty = dy + y;
            if (tx < 0 || ty < 0 || tx >= cw || ty >= ch) continue;
            for (j = 0; j < MP_SCALE; j++)
                for (i = 0; i < MP_SCALE; i++) {
                    const uint8_t *s = g_px + ((size_t)(y * MP_SCALE + j) * MP_W +
                                               (size_t)(x * MP_SCALE + i)) * 4;
                    a += s[3];
                    for (k = 0; k < 3; k++) c[k] += (unsigned)s[k] * s[3];
                }
            if (a == 0) continue;
            d = rgb + ((size_t)ty * (size_t)cw + (size_t)tx) * 3;
            for (k = 0; k < 3; k++) {
                unsigned full = 255u * MP_SCALE * MP_SCALE;
                d[k] = (uint8_t)((c[k] + d[k] * (full - a) + full / 2) / full);
            }
        }
}
