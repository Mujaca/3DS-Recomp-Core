/* Texturpakete, siehe texpack.h. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "png.h"
#include "texpack.h"

#define SCALE 4u
#define LEVELS 3u
#define TP_BITS 12                      /* Eintraege: Inhalte, nach denen gefragt wurde */
#define TP_N (1u << TP_BITS)
#define THREADS 2
#define REL(T, p) do { if (p) { T##_Release(p); (p) = NULL; } } while (0)

typedef struct {
    uint64_t hash;
    uint32_t fmt, w, h;
    int rank;                           /* kleiner gewinnt */
    wchar_t *path;
} File;

/* state: 0 frei, 1 bestellt, 2 im Faden, 3 geladen, 4 fertig, -1 nicht im
 * Paket oder unlesbar, 5 freigegeben (bei Bedarf neu bestellen). Zwischen
 * 1 und 3 gehoert rgba dem Faden. */
typedef struct {
    uint64_t key;
    uint32_t fmt, w, h;
    volatile LONG state;
    int file;
    unsigned char *rgba;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    unsigned long long bytes, last_use, again;   /* again: vorher nicht neu bestellen */
} Entry;

static File *g_files;
static int g_n, g_cap, g_enabled = 1, g_sync;
static Entry g_e[TP_N];
static int g_used, g_wait, g_ready;
static unsigned long long g_clock, g_bytes, g_budget;
static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static HANDLE g_ev, g_thread[THREADS];

/* ---- CityHash64 (Google, MIT), Fassung 1.1; hier nur ab 65 Bytes ---- */
#define K0 0xC3A5C85C97CB3127ull
#define K1 0xB492B66FBE98F273ull
#define K2 0x9AE16A3B2F90404Full
typedef struct { uint64_t a, b; } Pair;
static uint64_t f64(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint64_t rot(uint64_t v, int s) { return v >> s | v << (64 - s); }
static uint64_t smix(uint64_t v) { return v ^ v >> 47; }
static uint64_t h16(uint64_t u, uint64_t v)
{
    const uint64_t m = 0x9DDFEA08EB382D69ull;
    uint64_t a = smix((u ^ v) * m), b = smix((v ^ a) * m);
    return b * m;
}
static Pair weak(const unsigned char *s, uint64_t a, uint64_t b)
{
    uint64_t z = f64(s + 24), c;
    Pair r;
    a += f64(s);
    b = rot(b + a + z, 21);
    c = a;
    a += f64(s + 8);
    a += f64(s + 16);
    b += rot(a, 44);
    r.a = a + z;
    r.b = b + c;
    return r;
}
static uint64_t city(const unsigned char *s, size_t n)
{
    uint64_t x = f64(s + n - 40), y = f64(s + n - 16) + f64(s + n - 56),
             z = h16(f64(s + n - 48) + n, f64(s + n - 24)), t;
    Pair v = weak(s + n - 64, n, z), w = weak(s + n - 32, y + K1, x);
    x = x * K1 + f64(s);
    n = (n - 1) & ~(size_t)63;
    do {
        x = rot(x + y + v.a + f64(s + 8), 37) * K1;
        y = rot(y + v.b + f64(s + 48), 42) * K1;
        x ^= w.b;
        y += v.a + f64(s + 40);
        z = rot(z + w.a, 33) * K1;
        v = weak(s, v.b * K1, x + w.a);
        w = weak(s + 32, z + w.b, y + f64(s + 16));
        t = z; z = x; x = t;
        s += 64;
        n -= 64;
    } while (n);
    return h16(h16(v.a, w.a) + smix(y) * K1 + z, h16(v.b, w.b) + x);
}

/* Citra hasht das Bild so, wie es dort im Grafikspeicher lag: von unten nach
 * oben; die Formate 0 bis 4 in ihren eigenen Bytes, alle anderen als RGBA8. */
uint64_t texpack_hash(const unsigned char *rgba, uint32_t fmt, uint32_t w, uint32_t h)
{
    unsigned char *b = (unsigned char *)malloc((size_t)w * h * 4u), *o = b;
    uint64_t r;
    uint32_t x, y;
    if (!b || (size_t)w * h < 64u) { free(b); return 0; }
    for (y = h; y-- > 0; ) {
        const unsigned char *p = rgba + (size_t)y * w * 4u;
        if (fmt > 4u) { memcpy(o, p, w * 4u); o += w * 4u; continue; }
        for (x = 0; x < w; x++, p += 4) {
            unsigned v;
            if (fmt < 2u) {
                if (fmt == 0u) *o++ = p[3];
                *o++ = p[2]; *o++ = p[1]; *o++ = p[0];
                continue;
            }
            v = fmt == 2u ? (p[0] >> 3) << 11 | (p[1] >> 3) << 6 | (p[2] >> 3) << 1 | p[3] >> 7
              : fmt == 3u ? (p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3
                          : (p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4;
            *o++ = (unsigned char)v;
            *o++ = (unsigned char)(v >> 8);
        }
    }
    r = city(b, (size_t)(o - b));
    free(b);
    return r;
}

/* ---- Verzeichnis ---- */
/* Beginnt s mit w (klein geschrieben)? Gross und klein egal. */
static int starts(const wchar_t *s, const wchar_t *w)
{
    for (; *w; s++, w++)
        if ((*s >= L'A' && *s <= L'Z' ? *s + 32 : *s) != *w) return 0;
    return 1;
}

static int parse(const wchar_t *n, File *f)
{
    const wchar_t *p = n;
    size_t len = wcslen(n);
    unsigned v[2] = { 0, 0 };
    int i;
    if (len < 28 || wcsncmp(n, L"tex1_", 5) != 0 || !starts(n + len - 4, L".png")) return 0;
    p += 5;
    for (i = 0; i < 2; i++) {
        if (*p < L'0' || *p > L'9') return 0;
        while (*p >= L'0' && *p <= L'9' && v[i] < 10000u) v[i] = v[i] * 10u + (unsigned)(*p++ - L'0');
        if (*p++ != (i ? L'_' : L'x')) return 0;
    }
    f->w = v[0]; f->h = v[1];
    f->hash = 0;
    for (i = 0; i < 16; i++, p++) {
        unsigned d = *p >= L'0' && *p <= L'9' ? (unsigned)(*p - L'0')
                   : *p >= L'A' && *p <= L'F' ? (unsigned)(*p - L'A') + 10u
                   : *p >= L'a' && *p <= L'f' ? (unsigned)(*p - L'a') + 10u : 99u;
        if (d > 15u) return 0;
        f->hash = f->hash << 4 | d;
    }
    if (*p++ != L'_' || *p < L'0' || *p > L'9') return 0;
    f->fmt = (unsigned)(*p++ - L'0');
    if (*p >= L'0' && *p <= L'9') f->fmt = f->fmt * 10u + (unsigned)(*p++ - L'0');
    /* "..._13 (2).png": Zweitfassung, nur wenn es keine andere gibt */
    f->rank = *p == L'.' ? 0 : 1;
    return f->fmt <= 13u && f->w >= 8u && f->h >= 8u && f->w <= 1024u && f->h <= 1024u;
}

static int contains(const wchar_t *s, const wchar_t *w)
{
    for (; *s; s++) if (starts(s, w)) return 1;
    return 0;
}

static void scan(const wchar_t *dir, int rank, int language, int depth)
{
    static const wchar_t *const lang[6] = { NULL, L"english", L"french", L"german", L"italian", L"spanish" };
    size_t n = wcslen(dir);
    wchar_t *p = (wchar_t *)malloc((n + MAX_PATH + 4) * sizeof(wchar_t));
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (!p) return;
    wcscpy(p, dir);
    wcscpy(p + n, L"\\*");
    h = FindFirstFileW(p, &fd);
    if (h == INVALID_HANDLE_VALUE) { free(p); return; }
    do {
        File f;
        if (fd.cFileName[0] == L'.' || wcslen(fd.cFileName) >= MAX_PATH) continue;
        wcscpy(p + n + 1, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            int i, r = rank;
            for (i = 1; i < 6; i++)
                if (contains(fd.cFileName, lang[i])) r = i == language ? 0 : i == 1 ? 4 : 6;
            if (depth < 12) scan(p, r, language, depth + 1);
            continue;
        }
        if (!parse(fd.cFileName, &f)) continue;
        if (g_n == g_cap) {
            int c = g_cap ? g_cap * 2 : 1024;
            File *q = (File *)realloc(g_files, (size_t)c * sizeof(File));
            if (!q) break;
            g_files = q;
            g_cap = c;
        }
        f.rank += rank;
        f.path = _wcsdup(p);
        if (f.path) g_files[g_n++] = f;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    free(p);
}

static int file_cmp(const void *a, const void *b)
{
    const File *x = (const File *)a, *y = (const File *)b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    return wcscmp(x->path, y->path);
}

int texpack_init(const char *dir, int language)
{
    wchar_t w[MAX_PATH * 2];
    int i, k = 0;
    if (g_n) return g_n;
    /* aus port.ini UTF-8, von der Kommandozeile die Codepage des Systems */
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, w, MAX_PATH * 2) <= 0 &&
        MultiByteToWideChar(CP_ACP, 0, dir, -1, w, MAX_PATH * 2) <= 0) return 0;
    scan(w, 2, language, 0);
    if (g_n) qsort(g_files, (size_t)g_n, sizeof(File), file_cmp);
    for (i = 0; i < g_n; i++) {
        if (k && g_files[k - 1].hash == g_files[i].hash) { free(g_files[i].path); continue; }
        g_files[k++] = g_files[i];
    }
    g_n = k;
    return g_n;
}

int texpack_count(void) { return g_n; }
void texpack_enable(int on) { g_enabled = on != 0; }
int texpack_on(void) { return g_enabled && g_n > 0; }
void texpack_sync(int on) { g_sync = on; }

/* ---- Laden ---- */
/* Auf das Vierfache des Originals bringen: groessere gemittelt, kleinere
 * bilinear. Die Zeilen stehen im Paket schon so herum wie in den Texturen. */
static unsigned char *fit(const unsigned char *s, uint32_t sw, uint32_t sh, uint32_t w, uint32_t h, uint32_t fmt)
{
    unsigned char *o = (unsigned char *)malloc((size_t)w * h * 4u);
    int opaque = fmt == 1u || fmt == 3u || fmt == 12u, dark = fmt == 8u || fmt == 11u;
    uint32_t x, y, c;
    if (!o) return NULL;
    for (y = 0; y < h; y++) {
        unsigned char *d = o + (size_t)y * w * 4u;
        if (sw == w && sh == h) memcpy(d, s + (size_t)y * w * 4u, w * 4u);
        else for (x = 0; x < w; x++) {
            uint32_t x0 = (uint32_t)((uint64_t)x * sw / w), x1 = (uint32_t)((uint64_t)(x + 1u) * sw / w);
            uint32_t y0 = (uint32_t)((uint64_t)y * sh / h), y1 = (uint32_t)((uint64_t)(y + 1u) * sh / h);
            if (x1 - x0 >= 1u && y1 - y0 >= 1u) {       /* verkleinern */
                uint32_t sum[4] = { 0, 0, 0, 0 }, i, j, a = 0, n = (x1 - x0) * (y1 - y0);
                for (j = y0; j < y1; j++)
                    for (i = x0; i < x1; i++) {
                        const unsigned char *q = s + ((size_t)j * sw + i) * 4u;
                        /* nach Deckkraft gewichtet, sonst faerbt unsichtbares RGB die Raender */
                        for (c = 0; c < 3u; c++) sum[c] += q[c] * (q[3] + 1u);
                        sum[3] += q[3];
                        a += q[3] + 1u;
                    }
                for (c = 0; c < 3u; c++) d[x * 4u + c] = (unsigned char)((sum[c] + a / 2u) / a);
                d[x * 4u + 3u] = (unsigned char)((sum[3] + n / 2u) / n);
            } else {
                float fx = ((float)x + 0.5f) * (float)sw / (float)w - 0.5f;
                float fy = ((float)y + 0.5f) * (float)sh / (float)h - 0.5f;
                uint32_t ax, ay, bx, by;
                if (fx < 0.0f) fx = 0.0f;
                if (fy < 0.0f) fy = 0.0f;
                ax = (uint32_t)fx; ay = (uint32_t)fy;
                bx = ax + 1u < sw ? ax + 1u : sw - 1u; by = ay + 1u < sh ? ay + 1u : sh - 1u;
                fx -= (float)ax; fy -= (float)ay;
                for (c = 0; c < 4u; c++) {
#define P(X, Y) (float)s[((size_t)(Y) * sw + (X)) * 4u + c]
                    float t = P(ax, ay) + (P(bx, ay) - P(ax, ay)) * fx;
                    float b = P(ax, by) + (P(bx, by) - P(ax, by)) * fx;
#undef P
                    d[x * 4u + c] = (unsigned char)(t + (b - t) * fy + 0.5f);
                }
            }
        }
        /* Kanaele, die das Format nicht hat, wie der Dekoder: 255 bzw. 0 */
        if (opaque) for (x = 0; x < w; x++) d[x * 4u + 3u] = 255;
        if (dark) for (x = 0; x < w; x++) d[x * 4u] = d[x * 4u + 1u] = d[x * 4u + 2u] = 0;
    }
    return o;
}

static unsigned char *load(const Entry *e)
{
    unsigned char *b = NULL, *p = NULL, *o = NULL;
    uint32_t w, h;
    long n = 0;
    FILE *f = _wfopen(g_files[e->file].path, L"rb");
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0 &&
        (b = (unsigned char *)malloc((size_t)n)) != NULL && fread(b, 1, (size_t)n, f) == (size_t)n)
        p = png_decode(b, (size_t)n, &w, &h);
    fclose(f);
    free(b);
    if (p) o = fit(p, w, h, e->w * SCALE, e->h * SCALE, e->fmt);
    free(p);
    if (!o) printf("[texturen] nicht lesbar: %ls\n", g_files[e->file].path);
    return o;
}

static DWORD WINAPI worker(LPVOID arg)
{
    (void)arg;
    for (;;) {
        unsigned i;
        WaitForSingleObject(g_ev, INFINITE);
        for (i = 0; i < TP_N; i++)
            if (g_e[i].state == 1 && InterlockedCompareExchange(&g_e[i].state, 2, 1) == 1) {
                SetEvent(g_ev);         /* der andere Faden hilft mit */
                g_e[i].rgba = load(&g_e[i]);
                InterlockedExchange(&g_e[i].state, 3);
            }
    }
}

static int same(const Entry *e, uint64_t key, uint32_t fmt, uint32_t w, uint32_t h)
{
    return e->key == key && e->fmt == fmt && e->w == w && e->h == h;
}

static Entry *slot(uint64_t key, uint32_t fmt, uint32_t w, uint32_t h)
{
    uint32_t i = (uint32_t)((key ^ (uint64_t)(w << 20 | h << 8 | fmt)) * 0x9E3779B97F4A7C15ull >> (64 - TP_BITS));
    while (g_e[i].state != 0 && !same(&g_e[i], key, fmt, w, h)) i = (i + 1u) & (TP_N - 1u);
    return &g_e[i];
}

static void order(Entry *e)
{
    int i;
    if (!g_ev) {
        g_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        for (i = 0; i < THREADS; i++) {
            g_thread[i] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
            if (g_thread[i]) SetThreadPriority(g_thread[i], THREAD_PRIORITY_BELOW_NORMAL);
        }
    }
    g_wait++;
    InterlockedExchange(&e->state, 1);
    SetEvent(g_ev);
}

void *texpack_find(uint64_t key, uint32_t fmt, uint32_t w, uint32_t h, int *want)
{
    Entry *e = slot(key, fmt, w, h);
    *want = 0;
    if (e->state == 0) {
        *want = g_used < (int)(TP_N * 3u / 4u);
        return NULL;
    }
    e->last_use = ++g_clock;
    if (e->state == 5 && g_clock >= e->again) order(e);
    return e->state == 4 ? e->srv : NULL;
}

void texpack_ask(uint64_t key, uint32_t fmt, uint32_t w, uint32_t h, const unsigned char *rgba)
{
    Entry *e = slot(key, fmt, w, h);
    uint64_t hash;
    int lo = 0, hi = g_n;
    if (e->state != 0 || g_used >= (int)(TP_N * 3u / 4u)) return;
    hash = texpack_hash(rgba, fmt, w, h);
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (g_files[m].hash < hash) lo = m + 1; else hi = m;
    }
    e->key = key; e->fmt = fmt; e->w = w; e->h = h;
    e->last_use = ++g_clock;
    g_used++;
    e->file = lo;
    if (lo < g_n && g_files[lo].hash == hash && g_files[lo].w == w && g_files[lo].h == h) order(e);
    else e->state = -1;
}

static void drop(Entry *e)
{
    REL(ID3D11ShaderResourceView, e->srv);
    REL(ID3D11Texture2D, e->tex);
    g_bytes -= e->bytes;
    e->bytes = 0;
    if (e->state == 4) { g_ready--; e->state = 5; }
}

/* Alles Unbekannte und Gemerkte vergessen, wenn die Tafel voll ist (nach sehr
 * vielen Gebieten); wartet ein Faden noch, spaeter. */
static void forget(void)
{
    unsigned i;
    if (g_used < (int)(TP_N * 3u / 4u) || g_wait) return;
    for (i = 0; i < TP_N; i++) drop(&g_e[i]);
    memset(g_e, 0, sizeof(g_e));
    g_used = 0;
}

static int upload(Entry *e)
{
    D3D11_TEXTURE2D_DESC td;
    unsigned long long need = (unsigned long long)e->w * e->h * SCALE * SCALE * 4u * 21u / 16u;
    unsigned i;
    while (g_bytes + need > g_budget) {
        Entry *old = NULL;
        for (i = 0; i < TP_N; i++)
            if (g_e[i].state == 4 && (old == NULL || g_e[i].last_use < old->last_use)) old = &g_e[i];
        if (old == NULL || g_clock - old->last_use < 4096ull) return 0;     /* alles in Gebrauch */
        drop(old);
    }
    memset(&td, 0, sizeof(td));
    td.Width = e->w * SCALE;
    td.Height = e->h * SCALE;
    td.MipLevels = LEVELS;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &e->tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)e->tex, NULL, &e->srv))) {
        drop(e);
        return 0;
    }
    ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)e->tex, 0, NULL, e->rgba, td.Width * 4u, 0);
    ID3D11DeviceContext_GenerateMips(g_ctx, e->srv);
    e->bytes = need;
    g_bytes += need;
    return 1;
}

static void budget(unsigned long long vram)
{
    IDXGIDevice *dx = NULL;
    IDXGIAdapter *ad = NULL;
    if (!vram && SUCCEEDED(ID3D11Device_QueryInterface(g_dev, &IID_IDXGIDevice, (void **)&dx))) {
        if (SUCCEEDED(IDXGIDevice_GetAdapter(dx, &ad))) {
            DXGI_ADAPTER_DESC d;
            if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &d))) vram = (unsigned long long)d.DedicatedVideoMemory;
            IDXGIAdapter_Release(ad);
        }
        IDXGIDevice_Release(dx);
    }
    /* ein Viertel des Grafikspeichers, 256 MB bis 2 GB */
    g_budget = vram / 4ull;
    if (g_budget < 256ull << 20) g_budget = 256ull << 20;
    if (g_budget > 2048ull << 20) g_budget = 2048ull << 20;
}

void texpack_step(void *device, void *context, unsigned long long vram)
{
    unsigned i;
    unsigned long long sent = 0;
    if (!g_dev) {
        g_dev = (ID3D11Device *)device;
        g_ctx = (ID3D11DeviceContext *)context;
        budget(vram);
    }
    forget();
    for (i = 0; i < TP_N && g_wait; i++) {
        Entry *e = &g_e[i];
        if (g_sync) while (e->state == 1 || e->state == 2) Sleep(1);
        if (e->state != 3) continue;
        /* hoechstens ein grosses oder einige kleine Bilder je Liste */
        if (sent && !g_sync && sent + (unsigned long long)e->w * e->h * 64u > 8ull << 20) break;
        sent += (unsigned long long)e->w * e->h * 64u;
        if (e->rgba == NULL) e->state = -1;
        else if (upload(e)) { e->state = 4; g_ready++; }
        else { e->state = 5; e->again = g_clock + 200000ull; }      /* kein Platz */
        free(e->rgba);
        e->rgba = NULL;
        g_wait--;
    }
}

void texpack_release(void)
{
    unsigned i;
    for (i = 0; i < TP_N; i++) drop(&g_e[i]);
    g_dev = NULL;
    g_ctx = NULL;
}

void texpack_stats(int *ready, unsigned long long *bytes, int *waiting)
{
    *ready = g_ready;
    *bytes = g_bytes;
    *waiting = g_wait;
}
