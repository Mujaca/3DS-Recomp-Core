/* 2D-Texturen vierfach neu zeichnen, siehe hw_upscale.h. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <initguid.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hw_upscale.h"
#include "hw_upscale_net.h"

#define NET_F 8                 /* 32 Kanaele = 8 float4 */
#define NET_MID 6
#define NET_LAYERS (NET_MID + 2)
#define BORDER 8                /* Reichweite des Netzes: 8 Lagen 3x3 */
#define TILE 128
#define TILE_MAX (TILE + 2 * BORDER)
#define HWU_N 1024

/* Welches Netz mit welchem Eingang. Reihenfolge wie "mode" im Shader. */
enum { IN_ALPHA, IN_RED, IN_RGBA };
enum { NET_COLOR, NET_TEXT, NET_OPACITY, NETS };
enum { OUT_ALPHA_KEEP, OUT_ALPHA_ONLY, OUT_LUM, OUT_COLOR, OUT_COLOR_ALPHA };

static const char k_hlsl[] =
    "cbuffer P : register(b0) { int4 p_size; int4 p_tile; uint4 p_mode; };\n"
    /* Gewichte einer Lage: [9][IG][OG][4] Zeilen, dann OG Versaetze */
    "cbuffer W : register(b1) { float4 w[4096]; };\n"
    "Texture2D<float4> src : register(t0);\n"
    "Buffer<float4> fin : register(t1);\n"
    "Buffer<float4> alp : register(t2);\n"
    "RWBuffer<float4> fout : register(u0);\n"
    "RWTexture2D<unorm float4> dst : register(u1);\n"
    /* p_size: Textur w, h, Wrap s, t; p_tile: Ursprung, Groesse mit Rand */
    "int wrapc(int m, int v, int n) {\n"
    "  if (m == 2) return ((v % n) + n) % n;\n"
    "  if (m == 3) { v = ((v % (2 * n)) + 2 * n) % (2 * n); return v < n ? v : 2 * n - 1 - v; }\n"
    "  return clamp(v, 0, n - 1);\n"
    "}\n"
    /* p_mode.x: Eingang (IN_*). Liest ein Netz alles und schreibt nur einen
       Wert (OG 4), ist das die Deckkraft: Tail rechnet dann mit Alpha weiter. */
    "#if defined(OG) && OG == 4\n"
    "#define IN_A (p_mode.x != 1u)\n"
    "#else\n"
    "#define IN_A (p_mode.x == 0u)\n"
    "#endif\n"
    "float4 texel(int2 q) {\n"
    "  float4 c = src.Load(int3(wrapc(p_size.z, q.x, p_size.x), wrapc(p_size.w, q.y, p_size.y), 0));\n"
    "  return IN_A ? float4(c.a, 0, 0, 0) : p_mode.x == 1u ? float4(c.r, 0, 0, 0) : c;\n"
    "}\n"
    "int at(int2 q) { q = clamp(q, 0, p_tile.zw - 1); return (q.y * p_tile.z + q.x) * 8; }\n"
    "#define ROWS(O) float4(dot(w[b + (O) * 4], v), dot(w[b + (O) * 4 + 1], v), \\\n"
    "                       dot(w[b + (O) * 4 + 2], v), dot(w[b + (O) * 4 + 3], v))\n"
    "[numthreads(8, 8, 1)] void Head(int3 id : SV_DispatchThreadID) {\n"
    "  if (any(id.xy >= p_tile.zw)) return;\n"
    "  float4 a[8]; int o;\n"
    "  [unroll] for (o = 0; o < 8; o++) a[o] = w[9 * 8 * 4 + o];\n"
    "  [loop] for (int t = 0; t < 9; t++) {\n"
    "    float4 v = texel(id.xy + p_tile.xy + int2(t % 3, t / 3) - 1);\n"
    "    int b = t * 32;\n"
    "    [unroll] for (o = 0; o < 8; o++) a[o] += ROWS(o);\n"
    "  }\n"
    "  int q = at(id.xy);\n"
    "  [unroll] for (o = 0; o < 8; o++) fout[q + o] = max(a[o], 0.0);\n"
    "}\n"
    "[numthreads(8, 8, 1)] void Mid(int3 id : SV_DispatchThreadID) {\n"
    "  if (any(id.xy >= p_tile.zw)) return;\n"
    "  float4 a[8]; int o;\n"
    "  [unroll] for (o = 0; o < 8; o++) a[o] = w[9 * 8 * 8 * 4 + o];\n"
    "  [loop] for (int t = 0; t < 9; t++) {\n"
    "    int n = at(id.xy + int2(t % 3, t / 3) - 1);\n"
    "    [loop] for (int i = 0; i < 8; i++) {\n"
    "      float4 v = fin[n + i];\n"
    "      int b = (t * 8 + i) * 32;\n"
    "      [unroll] for (o = 0; o < 8; o++) a[o] += ROWS(o);\n"
    "    }\n"
    "  }\n"
    "  int q = at(id.xy);\n"
    "  [unroll] for (o = 0; o < 8; o++) fout[q + o] = fin[q + o] + max(a[o], 0.0);\n"
    "}\n"
    "#ifdef OG\n"
    /* linear zwischen den Texelmitten, Pixel (x, y) von 4x4 im mittleren Texel */
    "float4 lin(float4 nb[9], int x, int y) {\n"
    "  float2 f = float2(x, y) * 0.25 + 0.625;\n"
    "  int i = x < 2 ? 0 : 1, j = y < 2 ? 0 : 1;\n"
    "  f -= float2(i, j);\n"
    "  return lerp(lerp(nb[j * 3 + i], nb[j * 3 + i + 1], f.x),\n"
    "              lerp(nb[j * 3 + i + 3], nb[j * 3 + i + 4], f.x), f.y);\n"
    "}\n"
    /* Sanfte Stufe: wie klar laeuft hier eine Kante? Aus den 4x4 Zellen
       zwischen je vier Texeln um s: gerichteter Anteil der Steigungen gegen
       alle Unterschiede. Gerade und schraege Kanten 1 bis 0,5; Karomuster,
       Koerner und Tupfer aus wenigen Texeln gegen 0. Dort raet das Netz nur. */
    "float edge(int2 s) {\n"
    "  float xx = 0.0, yy = 0.0, xy = 0.0, all4 = 1e-6;\n"
    "  [loop] for (int i = 0; i < 16; i++) {\n"
    "    int2 o = int2(i % 4, i / 4) - 2;\n"
    "    float4 a = texel(s + o), b = texel(s + o + int2(1, 0));\n"
    "    float4 c = texel(s + o + int2(0, 1)), d = texel(s + o + 1);\n"
    "    float g = (o.x == -2 || o.x == 1 ? 0.5 : 1.0) * (o.y == -2 || o.y == 1 ? 0.5 : 1.0);\n"
    "#if OG != 4\n"
    "    a.a = b.a = c.a = d.a = 0.0;\n"
    "#endif\n"
    "    float4 x = 0.5 * (b - a + d - c), y = 0.5 * (c - a + d - b);\n"
    "    xx += g * dot(x, x); yy += g * dot(y, y); xy += g * dot(x, y);\n"
    "    all4 += g * 0.5 * (dot(b - a, b - a) + dot(d - c, d - c) + dot(c - a, c - a) + dot(d - b, d - b));\n"
    "  }\n"
    "  return smoothstep(0.2, 0.45, sqrt((xx - yy) * (xx - yy) + 4.0 * xy * xy) / all4);\n"
    "}\n"
    "[numthreads(8, 8, 1)] void Tail(int3 id : SV_DispatchThreadID) {\n"
    "  int2 g = id.xy + 8;\n"                     /* ohne Rand */
    "  int2 s = p_tile.xy + g;\n"
    "  if (any(g >= p_tile.zw - 8) || any(s >= p_size.xy)) return;\n"
    "  float4 a[OG]; int o;\n"
    "  [unroll] for (o = 0; o < OG; o++) a[o] = w[9 * 8 * OG * 4 + o];\n"
    "  [loop] for (int t = 0; t < 9; t++) {\n"
    "    int n = at(g + int2(t % 3, t / 3) - 1);\n"
    "    [loop] for (int i = 0; i < 8; i++) {\n"
    "      float4 v = fin[n + i];\n"
    "      int b = (t * 8 + i) * OG * 4;\n"
    "      [unroll] for (o = 0; o < OG; o++) a[o] += ROWS(o);\n"
    "    }\n"
    "  }\n"
    "  int q = (g.y * p_tile.z + g.x) * 4;\n"
    "  float4 c = texel(s);\n"
    /* In glatten Verlaeufen (weiche Schatten, Himmel) erfindet das Netz feine
       Muster. Dort wird nur linear gemischt (sm: Anteil): wo die Nachbarn
       kaum schwanken oder gegenueberliegende sich ausgleichen (gerader
       Verlauf), ohne dass es eine geglaettete Kante ist. */
    "  float4 nb[9], mn = c, mx = c, cv = 0.0;\n"
    "  int j;\n"
    "  [unroll] for (j = 0; j < 9; j++) {\n"
    "    nb[j] = texel(s + int2(j % 3, j / 3) - 1);\n"
    "    mn = min(mn, nb[j]); mx = max(mx, nb[j]);\n"
    "  }\n"
    "  [unroll] for (j = 0; j < 4; j++) cv = max(cv, abs(nb[j] + nb[8 - j] - 2.0 * c));\n"
    "  float4 lo = p_mode.z != 0u ? mn : 0.0, hi = p_mode.z != 0u ? mx : 1.0;\n"
    "  mx = (mx - mn) * 255.0; cv *= 255.0;\n"
    "#if OG == 4\n"
    "  float df = mx.x, cu = cv.x, k0 = 20.0;\n"
    "#else\n"
    "  float df = max(mx.r, max(mx.g, mx.b)), cu = max(cv.r, max(cv.g, cv.b)), k0 = 8.0;\n"
    "#endif\n"
    "  float sm = max(1.0 - smoothstep(8.0, 24.0, df),\n"
    "                 (1.0 - smoothstep(k0, k0 * 2.5, cu)) * (1.0 - smoothstep(70.0, 130.0, df)));\n"
    "  if (p_mode.z == 1u) sm = max(sm, 1.0 - edge(s));\n"
    "  if (p_mode.z != 0u && p_mode.y == 0u) sm = 1.0;\n"
    "#if OG == 4\n"
    /* p_mode.y: 0 Deckkraft fuer die Farbe merken, 1 nur Deckkraft, 2 Helligkeit */
    "  [unroll] for (o = 0; o < 4; o++) {\n"
    "    float4 v = clamp(a[o] + c.x, lo.x, hi.x);\n"
    "    [unroll] for (int e = 0; e < 4; e++) v[e] = lerp(v[e], lin(nb, e, o).x, sm);\n"
    "    if (p_mode.y == 0u) fout[q + o] = v;\n"
    "    else [unroll] for (int k = 0; k < 4; k++)\n"
    "      dst[s * 4 + int2(k, o)] = p_mode.y == 1u ? float4(0, 0, 0, v[k]) : float4(v[k].xxx, 1);\n"
    "  }\n"
    "#else\n"
    "  [unroll] for (o = 0; o < 4; o++) {\n"
    "    float4 al = p_mode.y == 4u ? alp[q + o] : (float4)1.0;\n"
    "    [unroll] for (int k = 0; k < 4; k++) {\n"
    "      float3 v = clamp(c.rgb + float3(a[o][k], a[4 + o][k], a[8 + o][k]), lo.rgb, hi.rgb);\n"
    "      dst[s * 4 + int2(k, o)] = float4(lerp(v, lin(nb, k, o).rgb, sm), al[k]);\n"
    "    }\n"
    "  }\n"
    "#endif\n"
    "}\n"
    "#endif\n";

typedef struct {
    HwuKey k;
    int state;                  /* 0 frei, 1 wartet, 2 fertig, -1 passt nicht */
    unsigned char *rgba;        /* wartet: Quelle */
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    unsigned long long bytes, last_use, order;
} HwuEntry;

typedef struct { int32_t size[4], tile[4]; uint32_t mode[4]; } PData;

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static pD3DCompile g_compile;
static HwuEntry g_e[HWU_N];
static unsigned long long g_clock, g_order, g_bytes, g_budget;
static int g_wait;
static unsigned long long g_pre;       /* hwu_set_precompiled */
#define CS_N 4                          /* Head, Mid, Tail 4, Tail 12 */
static HANDLE g_thread[CS_N];
static unsigned char *g_code[CS_N];
static size_t g_size[CS_N];
static ID3D11ComputeShader *g_cs[CS_N];
static ID3D11Buffer *g_pcb, *g_wcb[NETS][NET_LAYERS], *g_fb[3];
static ID3D11UnorderedAccessView *g_fuav[3];
static ID3D11ShaderResourceView *g_fsrv[3];
static int g_state;                     /* 0 uebersetzt, 1 bereit, -1 aus */
/* laufendes Bild */
static HwuEntry *g_job;
static ID3D11Texture2D *g_src;
static ID3D11ShaderResourceView *g_src_srv;
static ID3D11UnorderedAccessView *g_dst_uav;
static int g_tx, g_ty;

#define REL(T, p) do { if (p) { T##_Release(p); (p) = NULL; } } while (0)

static float half_to_float(unsigned short h)
{
    unsigned s = (h >> 15) & 1u, e = (h >> 10) & 31u, m = h & 1023u;
    float v = e == 0u ? (float)m / 16777216.0f
                      : (float)(1024u + m) * (e >= 25u ? (float)(1u << (e - 25u))
                                                       : 1.0f / (float)(1u << (25u - e)));
    return s ? -v : v;
}

/* Bytecode neben dem des Texturfilters: <exe-Ordner>\\shadercache\\upscale-
 * <hash>-<n>.bin, Schluessel ist der Quelltext. */
static void cache_path(char *out, size_t n, int i)
{
    char exe[MAX_PATH], *slash;
    uint64_t h = 0xCBF29CE484222325ull;
    const char *c;
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    for (c = k_hlsl; *c; c++) h = (h ^ (unsigned char)*c) * 0x100000001B3ull;
    if (len == 0 || len >= sizeof(exe) || (slash = strrchr(exe, '\\')) == NULL) strcpy(exe, ".");
    else *slash = '\0';
    snprintf(out, n, "%s\\shadercache\\upscale-%016llx-%d.bin", exe, (unsigned long long)h, i);
}

static int cache_load(int i)
{
    char p[MAX_PATH + 96];
    FILE *f;
    long sz;
    cache_path(p, sizeof(p), i);
    f = fopen(p, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) == 0 && (sz = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0) {
        g_code[i] = (unsigned char *)malloc((size_t)sz);
        if (g_code[i] && fread(g_code[i], 1, (size_t)sz, f) == (size_t)sz) g_size[i] = (size_t)sz;
    }
    fclose(f);
    if (g_size[i]) return 1;
    free(g_code[i]);
    g_code[i] = NULL;
    return 0;
}

static void cache_store(int i)
{
    char p[MAX_PATH + 96], tmp[MAX_PATH + 112], *slash;
    FILE *f;
    int ok;
    cache_path(p, sizeof(p), i);
    snprintf(tmp, sizeof(tmp), "%s", p);
    slash = strrchr(tmp, '\\');
    if (slash) { *slash = '\0'; CreateDirectoryA(tmp, NULL); }
    /* erst in eine Temporaerdatei, dann umbenennen: kein halber Cache */
    snprintf(tmp, sizeof(tmp), "%s.%lu.tmp", p, (unsigned long)GetCurrentProcessId());
    f = fopen(tmp, "wb");
    if (!f) return;
    ok = fwrite(g_code[i], 1, g_size[i], f) == g_size[i];
    if (fclose(f) != 0) ok = 0;
    if (!ok || !MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
}

/* Ein Thread je Shader: der laengste braucht einige Sekunden. */
static DWORD WINAPI compile_thread(LPVOID arg)
{
    static const D3D_SHADER_MACRO t4[2] = { { "OG", "4" }, { NULL, NULL } };
    static const D3D_SHADER_MACRO t12[2] = { { "OG", "12" }, { NULL, NULL } };
    static const char *const entry[CS_N] = { "Head", "Mid", "Tail", "Tail" };
    int i = (int)(intptr_t)arg;
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr;
    if (!g_pre && cache_load(i)) return 0;
    hr = g_compile(k_hlsl, strlen(k_hlsl), "hw_upscale", i == 2 ? t4 : i == 3 ? t12 : NULL,
                   NULL, entry[i], "cs_5_0", 0, 0, &blob, &err);
    if (FAILED(hr))
        fprintf(stderr, "[upscale] %s: %s\n", entry[i],
                err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
    if (err) ID3D10Blob_Release(err);
    if (FAILED(hr) || blob == NULL) return 1;
    g_code[i] = (unsigned char *)malloc(ID3D10Blob_GetBufferSize(blob));
    if (g_code[i]) {
        g_size[i] = ID3D10Blob_GetBufferSize(blob);
        memcpy(g_code[i], ID3D10Blob_GetBufferPointer(blob), g_size[i]);
        if (!g_pre) cache_store(i);
    }
    ID3D10Blob_Release(blob);
    return 0;
}

void hwu_set_precompiled(unsigned long long vram) { g_pre = vram; }

int hwu_init(void *device, void *context, void *compile)
{
    IDXGIDevice *dx = NULL;
    IDXGIAdapter *ad = NULL;
    int i;
    if (g_dev) return 1;
    if (!device || !context || !compile) return 0;
    g_dev = (ID3D11Device *)device;
    g_ctx = (ID3D11DeviceContext *)context;
    g_compile = (pD3DCompile)compile;
    g_state = 0;
    /* hoechstens ein Viertel des Grafikspeichers, hoechstens 1 GB */
    g_budget = 256ull << 20;
    if (g_pre / 4ull > g_budget) g_budget = g_pre / 4ull < (1ull << 30) ? g_pre / 4ull : 1ull << 30;
    if (!g_pre && SUCCEEDED(ID3D11Device_QueryInterface(g_dev, &IID_IDXGIDevice, (void **)&dx))) {
        if (SUCCEEDED(IDXGIDevice_GetAdapter(dx, &ad))) {
            DXGI_ADAPTER_DESC d;
            if (SUCCEEDED(IDXGIAdapter_GetDesc(ad, &d))) {
                unsigned long long q = (unsigned long long)d.DedicatedVideoMemory / 4ull;
                if (q > g_budget) g_budget = q < (1ull << 30) ? q : 1ull << 30;
            }
            IDXGIAdapter_Release(ad);
        }
        IDXGIDevice_Release(dx);
    }
    for (i = 0; i < CS_N; i++)
        g_thread[i] = CreateThread(NULL, 0, compile_thread, (LPVOID)(intptr_t)i, 0, NULL);
    return 1;
}

static void job_end(void)
{
    REL(ID3D11UnorderedAccessView, g_dst_uav);
    REL(ID3D11ShaderResourceView, g_src_srv);
    REL(ID3D11Texture2D, g_src);
    g_job = NULL;
}

static void entry_free(HwuEntry *e)
{
    if (e == g_job) job_end();
    if (e->state == 1) g_wait--;
    free(e->rgba);
    REL(ID3D11ShaderResourceView, e->srv);
    REL(ID3D11Texture2D, e->tex);
    g_bytes -= e->bytes;
    memset(e, 0, sizeof(*e));
}

void hwu_release(void)
{
    int i, k;
    for (i = 0; i < CS_N; i++) {
        if (!g_thread[i]) continue;
        WaitForSingleObject(g_thread[i], INFINITE);
        CloseHandle(g_thread[i]);
        g_thread[i] = NULL;
    }
    for (i = 0; i < HWU_N; i++) entry_free(&g_e[i]);
    for (i = 0; i < CS_N; i++) {
        REL(ID3D11ComputeShader, g_cs[i]);
        free(g_code[i]);
        g_code[i] = NULL;
        g_size[i] = 0;
    }
    for (i = 0; i < 3; i++) {
        REL(ID3D11UnorderedAccessView, g_fuav[i]);
        REL(ID3D11ShaderResourceView, g_fsrv[i]);
        REL(ID3D11Buffer, g_fb[i]);
    }
    REL(ID3D11Buffer, g_pcb);
    for (i = 0; i < NETS; i++)
        for (k = 0; k < NET_LAYERS; k++) REL(ID3D11Buffer, g_wcb[i][k]);
    g_dev = NULL;
    g_ctx = NULL;
    g_state = 0;
}

static int weights(int net, const unsigned short *v, size_t have, int out4)
{
    static float f[4096 * 4];
    int k;
    for (k = 0; k < NET_LAYERS; k++) {
        int ig = k == 0 ? 1 : NET_F, og = k == NET_LAYERS - 1 ? out4 : NET_F;
        size_t n = (size_t)(9 * ig * og * 16 + og * 4), i;
        D3D11_BUFFER_DESC bd;
        D3D11_SUBRESOURCE_DATA sd;
        if (n > have) return 0;
        for (i = 0; i < n; i++) f[i] = half_to_float(v[i]);
        memset(&bd, 0, sizeof(bd));
        memset(&sd, 0, sizeof(sd));
        bd.ByteWidth = (UINT)(n * sizeof(float));
        bd.Usage = D3D11_USAGE_IMMUTABLE;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        sd.pSysMem = f;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, &sd, &g_wcb[net][k]))) return 0;
        v += n;
        have -= n;
    }
    return have == 0;
}

static int prepare(void)
{
    D3D11_BUFFER_DESC bd;
    int i;
    if (g_state) return g_state > 0;
    for (i = 0; i < CS_N; i++)
        if (g_thread[i] && WaitForSingleObject(g_thread[i], 0) == WAIT_TIMEOUT) return 0;
    g_state = -1;
    for (i = 0; i < CS_N; i++)
        if (!g_size[i] ||
            FAILED(ID3D11Device_CreateComputeShader(g_dev, g_code[i], g_size[i], NULL, &g_cs[i])))
            return 0;
    if (!weights(NET_COLOR, k_net_farbe, sizeof(k_net_farbe) / 2, 12) ||
        !weights(NET_TEXT, k_net_schrift, sizeof(k_net_schrift) / 2, 4) ||
        !weights(NET_OPACITY, k_net_deckkraft, sizeof(k_net_deckkraft) / 2, 4))
        return 0;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = sizeof(PData);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_pcb))) return 0;
    for (i = 0; i < 3; i++) {
        UINT n = TILE_MAX * TILE_MAX * NET_F;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uv;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = n * 8u;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        memset(&sv, 0, sizeof(sv));
        sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sv.Buffer.NumElements = n;
        memset(&uv, 0, sizeof(uv));
        uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = n;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_fb[i])) ||
            FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_fb[i], &sv,
                                                         &g_fsrv[i])) ||
            FAILED(ID3D11Device_CreateUnorderedAccessView(g_dev, (ID3D11Resource *)g_fb[i], &uv,
                                                          &g_fuav[i])))
            return 0;
    }
    g_state = 1;
    printf("[upscale] Netze bereit, bis zu %llu MB\n", g_budget >> 20);
    return 1;
}

static int same(const HwuKey *a, const HwuKey *b)
{
    return a->hash == b->hash && a->fmt == b->fmt && a->w == b->w && a->h == b->h &&
           a->wrap_s == b->wrap_s && a->wrap_t == b->wrap_t && a->opacity == b->opacity &&
           a->world == b->world;
}

/* Je Schluessel acht feste Plaetze (Satz). */
static HwuEntry *lookup(const HwuKey *k)
{
    unsigned h = (unsigned)((k->hash * 0x9E3779B97F4A7C15ull) >> 32) % (HWU_N / 8) * 8u, i;
    for (i = 0; i < 8; i++)
        if (g_e[h + i].state && same(&g_e[h + i].k, k)) return &g_e[h + i];
    return NULL;
}

static HwuEntry *place(const HwuKey *k)
{
    unsigned h = (unsigned)((k->hash * 0x9E3779B97F4A7C15ull) >> 32) % (HWU_N / 8) * 8u, i;
    HwuEntry *old = &g_e[h];
    for (i = 0; i < 8; i++) {
        HwuEntry *e = &g_e[h + i];
        if (e->state == 0) return e;
        if (e->last_use < old->last_use) old = e;
    }
    entry_free(old);
    return old;
}

void *hwu_find(const HwuKey *k, int *want)
{
    HwuEntry *e;
    *want = 0;
    if (g_dev == NULL || g_state < 0 || k->w < 8u || k->h < 8u || k->w > 1024u || k->h > 1024u)
        return NULL;
    e = lookup(k);
    if (e == NULL) {
        *want = g_wait < 256;
        return NULL;
    }
    e->last_use = ++g_clock;
    return e->state == 2 ? e->srv : NULL;
}

/* Farbe durchsichtiger Texel aus den Nachbarn (tools/upscale/train.py fill):
 * das Farbnetz soll dort keine Kante zu beliebigem RGB sehen. */
static void fill_color(unsigned char *p, int w, int h)
{
    unsigned char *k = (unsigned char *)malloc((size_t)w * h), *n;
    int s, x, y, c, left = 0;
    if (!k) return;
    n = (unsigned char *)malloc((size_t)w * h);
    if (!n) { free(k); return; }
    for (x = 0; x < w * h; x++) {
        k[x] = p[x * 4 + 3] != 0;
        if (!k[x]) { p[x * 4] = p[x * 4 + 1] = p[x * 4 + 2] = 0; left++; }
    }
    for (s = 0; left && s < 4; s++) {
        memcpy(n, k, (size_t)w * h);
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
                int i = y * w + x, sum[3] = { 0, 0, 0 }, m = 0, d;
                if (k[i]) continue;
                for (d = 0; d < 4; d++) {
                    int X = x + dx[d], Y = y + dy[d], j = Y * w + X;
                    if (X < 0 || Y < 0 || X >= w || Y >= h || !k[j]) continue;
                    for (c = 0; c < 3; c++) sum[c] += p[j * 4 + c];
                    m++;
                }
                if (!m) continue;
                for (c = 0; c < 3; c++) p[i * 4 + c] = (unsigned char)((sum[c] + m / 2) / m);
                n[i] = 1;
                left--;
            }
        memcpy(k, n, (size_t)w * h);
    }
    free(k);
    free(n);
}

void hwu_add(const HwuKey *k, const unsigned char *rgba)
{
    HwuEntry *e;
    size_t n = (size_t)k->w * k->h * 4u, i;
    if (g_dev == NULL || g_state < 0) return;
    /* Aus einem Guss (Fuellflaechen, leere Flaechen): nichts zu zeichnen */
    for (i = 4; i < n && memcmp(rgba, rgba + i, 4) == 0; i += 4) { }
    e = place(k);
    e->k = *k;
    e->last_use = ++g_clock;
    e->state = -1;
    if (i >= n) return;
    e->rgba = (unsigned char *)malloc(n);
    if (!e->rgba) return;
    memcpy(e->rgba, rgba, n);
    if (k->opacity) fill_color(e->rgba, (int)k->w, (int)k->h);
    e->state = 1;
    e->order = ++g_order;
    g_wait++;
}

static int job_start(void)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    D3D11_UNORDERED_ACCESS_VIEW_DESC uv;
    HwuEntry *e = NULL;
    unsigned long long need;
    int i;
    /* zuletzt gebrauchte zuerst: das, was gerade zu sehen ist */
    for (i = 0; i < HWU_N; i++)
        if (g_e[i].state == 1 && (e == NULL || g_e[i].last_use > e->last_use)) e = &g_e[i];
    if (e == NULL) return 0;
    need = (unsigned long long)e->k.w * e->k.h * 16u * 4u * 21u / 16u;
    while (g_bytes + need > g_budget) {
        HwuEntry *old = NULL;
        for (i = 0; i < HWU_N; i++)
            if (g_e[i].state == 2 && (old == NULL || g_e[i].last_use < old->last_use)) old = &g_e[i];
        if (old == NULL || g_clock - old->last_use < 4096ull) {   /* alles in Gebrauch */
            goto fail;
        }
        entry_free(old);
    }
    memset(&td, 0, sizeof(td));
    memset(&sd, 0, sizeof(sd));
    td.Width = e->k.w; td.Height = e->k.h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    sd.pSysMem = e->rgba;
    sd.SysMemPitch = e->k.w * 4u;
    g_job = e;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, &sd, &g_src)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_src, NULL, &g_src_srv)))
        goto fail;
    td.Width *= HWU_SCALE; td.Height *= HWU_SCALE;
    td.MipLevels = 3;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    memset(&uv, 0, sizeof(uv));
    uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &e->tex))) goto fail;
    e->bytes = need;
    g_bytes += need;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)e->tex, NULL, &e->srv)) ||
        FAILED(ID3D11Device_CreateUnorderedAccessView(g_dev, (ID3D11Resource *)e->tex, &uv, &g_dst_uav)))
        goto fail;
    g_tx = g_ty = 0;
    return 1;
fail:
    {
        HwuKey k = e->k;
        entry_free(e);
        e->k = k;
        e->state = -1;
        e->last_use = g_clock;
    }
    return 0;
}

static void pass(int net, int in, int out, int tw, int th)
{
    static ID3D11ShaderResourceView *const no_srv[3];
    static ID3D11UnorderedAccessView *const no_uav[2];
    D3D11_MAPPED_SUBRESOURCE map;
    int k, a = 0;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_pcb, 0, D3D11_MAP_WRITE_DISCARD,
                                          0, &map))) {
        PData p;
        p.size[0] = (int32_t)g_job->k.w; p.size[1] = (int32_t)g_job->k.h;
        /* s waagerecht, t senkrecht; das Bild steht auf dem Kopf, fuer
           Wiederholen und Spiegeln ist das gleich */
        p.size[2] = g_job->k.wrap_s; p.size[3] = g_job->k.wrap_t;
        p.tile[0] = g_tx - BORDER; p.tile[1] = g_ty - BORDER;
        p.tile[2] = tw + 2 * BORDER; p.tile[3] = th + 2 * BORDER;
        p.mode[0] = (uint32_t)in; p.mode[1] = (uint32_t)out;
        p.mode[2] = (uint32_t)g_job->k.world;
        p.mode[3] = 0;
        memcpy(map.pData, &p, sizeof(p));
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_pcb, 0);
    }
    for (k = 0; k < NET_LAYERS; k++) {
        ID3D11Buffer *cb[2] = { g_pcb, g_wcb[net][k] };
        ID3D11ShaderResourceView *srv[3] = { g_src_srv, k ? g_fsrv[a] : NULL, NULL };
        ID3D11UnorderedAccessView *uav[2] = { g_fuav[a ^ 1], NULL };
        int last = k == NET_LAYERS - 1;
        int w = last ? tw : tw + 2 * BORDER, h = last ? th : th + 2 * BORDER;
        if (last) {
            uav[0] = out == OUT_ALPHA_KEEP ? g_fuav[2] : NULL;
            uav[1] = out == OUT_ALPHA_KEEP ? NULL : g_dst_uav;
            if (out == OUT_COLOR_ALPHA) srv[2] = g_fsrv[2];
        }
        ID3D11DeviceContext_CSSetShaderResources(g_ctx, 0, 3, no_srv);
        ID3D11DeviceContext_CSSetUnorderedAccessViews(g_ctx, 0, 2, uav, NULL);
        ID3D11DeviceContext_CSSetShaderResources(g_ctx, 0, 3, srv);
        ID3D11DeviceContext_CSSetConstantBuffers(g_ctx, 0, 2, cb);
        ID3D11DeviceContext_CSSetShader(g_ctx, g_cs[k == 0 ? 0 : !last ? 1 : net == NET_COLOR ? 3 : 2], NULL, 0);
        ID3D11DeviceContext_Dispatch(g_ctx, (UINT)(w + 7) / 8u, (UINT)(h + 7) / 8u, 1);
        a ^= 1;
    }
    ID3D11DeviceContext_CSSetUnorderedAccessViews(g_ctx, 0, 2, no_uav, NULL);
    ID3D11DeviceContext_CSSetShaderResources(g_ctx, 0, 3, no_srv);
}

/* Umlautpunkte. In kleinen Beschriftungen (Knopftexte) ist jeder Punkt ein
 * Texel breit und die Luecke dazwischen nur ein Texel mit halber Helligkeit;
 * das Netz macht daraus einen Balken. Das Muster selbst ist eindeutig: zwei
 * gleich helle Texel mit Abstand 2, ringsum leer, darunter ein Buchstabe.
 * Dort werden zwei runde Punkte gezeichnet. */
#define DOT_W 5                         /* Feld in Texeln, linker Punkt in Spalte 1 */
#define DOT_UP 2
#define DOT_H 14                        /* Zeilen im vierfachen Bild */

typedef struct { const unsigned char *p; int w, h, dark; } DotSrc;

static float ink(const DotSrc *s, int x, int y)
{
    const unsigned char *q;
    float l;
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return 0.0f;
    q = s->p + (y * s->w + x) * 4;
    l = (q[0] * 2.0f + q[1] * 5.0f + q[2]) / 8.0f;
    return q[3] * (s->dark ? 255.0f - l : l) / 255.0f;
}

static float ink_max(const DotSrc *s, int x0, int x1, int y0, int y1)
{
    float m = 0.0f, v;
    int x, y;
    for (y = y0; y <= y1; y++)
        for (x = x0; x <= x1; x++) if ((v = ink(s, x, y)) > m) m = v;
    return m;
}

static int dots_at(const DotSrc *s, int x, int y)
{
    float l = ink(s, x, y), r, p;
    if (l < 110.0f) return 0;
    r = ink(s, x + 2, y);
    p = l < r ? l : r;
    return p >= 110.0f && l <= 1.4f * p && r <= 1.4f * p && ink(s, x + 1, y) <= 0.78f * p &&
           ink_max(s, x - 1, x + 3, y - 2, y - 2) <= 0.2f * p &&
           ink_max(s, x - 1, x + 3, y - 1, y - 1) <= 0.62f * p &&
           ink_max(s, x - 2, x - 2, y - 1, y) <= 0.3f * p &&
           ink_max(s, x + 4, x + 4, y - 1, y) <= 0.3f * p &&
           ink(s, x - 1, y) <= 0.55f * p && ink(s, x + 3, y) <= 0.55f * p &&
           ink_max(s, x, x + 2, y + 1, y + 1) <= 0.62f * p &&
           ink_max(s, x - 1, x + 3, y + 2, y + 3) >= 0.75f * p;
}

static void dots_draw(const DotSrc *s, ID3D11Texture2D *tex, int x, int y)
{
    unsigned char px[DOT_H][DOT_W * 4][4];
    const unsigned char *a = s->p + (y * s->w + x) * 4, *b = a + 8;
    float cx[2], cy = 0.0f, sum = 0.0f, peak = ink(s, x, y), rad, v;
    D3D11_BOX box;
    int i, j, k, x0 = (x - 1) * 4, y0 = (y - DOT_UP) * 4;
    if (x < 1 || y < DOT_UP || x + 4 > s->w || (y + 2) * 4 > s->h * 4) return;
    if (ink(s, x + 2, y) > peak) peak = ink(s, x + 2, y);
    /* Mitte und Groesse aus der Verteilung auf die Nachbartexel */
    for (k = 0; k < 2; k++) {
        float n = 0.0f, m = 0.0f;
        for (i = k; i < k + 2; i++)
            for (j = -1; j <= 0; j++) {
                v = ink(s, x - 1 + (k ? i + 2 : i), y + j);
                n += v; m += v * (float)(k ? i + 2 : i); cy += v * (float)(j + DOT_UP);
            }
        cx[k] = (m / n + 0.5f) * 4.0f;
        sum += n;
    }
    cy = (cy / sum + 0.5f) * 4.0f;
    rad = (float)sqrt(sum / peak / 2.0f / 3.14159f);
    rad = 4.0f * (rad < 0.72f ? 0.72f : rad > 0.8f ? 0.8f : rad);
    for (j = 0; j < DOT_H; j++)
        for (i = 0; i < DOT_W * 4; i++) {
            /* neben den Punkten die eigene Farbe: sonst zieht das Mischen mit
               der naechsten Zeile eine helle Naht */
            const unsigned char *o = s->p + ((y - DOT_UP + j / 4) * s->w + x - 1 + i / 4) * 4;
            float c = -9.0f;
            for (k = 0; k < 2; k++) {
                float dx = (float)i + 0.5f - cx[k], dy = (float)j + 0.5f - cy;
                v = rad + 0.5f - (float)sqrt(dx * dx + dy * dy);
                if (v > c) c = v;
            }
            for (k = 0; k < 3; k++) px[j][i][k] = c > 0.0f || (c > -1.5f && j < DOT_H - 1) ? (unsigned char)((a[k] + b[k]) / 2) : o[k];
            if (c < 0.0f) c = 0.0f;
            px[j][i][3] = (unsigned char)((c > 1.0f ? 1.0f : c) * (float)(a[3] > b[3] ? a[3] : b[3]) + 0.5f);
        }
    box.left = (UINT)x0; box.top = (UINT)y0; box.front = 0;
    box.right = box.left + DOT_W * 4; box.bottom = box.top + DOT_H; box.back = 1;
    ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)tex, 0, &box, px, DOT_W * 16, 0);
}

static void dots(const HwuEntry *e)
{
    DotSrc s;
    int x, y;
    s.p = e->rgba; s.w = (int)e->k.w; s.h = (int)e->k.h;
    for (s.dark = 0; s.dark < 2; s.dark++)
        for (y = DOT_UP; y < s.h - 3; y++)
            for (x = 1; x < s.w - 3; x++)
                if (dots_at(&s, x, y)) dots_draw(&s, e->tex, x, y);
}

void hwu_step(int texels)
{
    if (g_dev == NULL || g_wait == 0 || !prepare()) return;
    while (texels > 0) {
        int tw, th;
        if (g_job == NULL && !job_start()) return;
        tw = (int)g_job->k.w - g_tx; if (tw > TILE) tw = TILE;
        th = (int)g_job->k.h - g_ty; if (th > TILE) th = TILE;
        switch (g_job->k.fmt) {
        case 8: case 11: pass(NET_TEXT, IN_ALPHA, OUT_ALPHA_ONLY, tw, th); break;      /* A8, A4 */
        case 7: case 10: pass(NET_TEXT, IN_RED, OUT_LUM, tw, th); break;               /* L8, L4 */
        case 1: case 3: case 12: pass(NET_COLOR, IN_RGBA, OUT_COLOR, tw, th); break;    /* ohne Alpha */
        default:
            /* Deckkraft: die Farbe trennt Buchstaben von ihrem Schatten.
               Hat Alpha eine andere Bedeutung, hilft die Farbe nicht. */
            if (g_job->k.opacity) pass(NET_OPACITY, IN_RGBA, OUT_ALPHA_KEEP, tw, th);
            else pass(NET_TEXT, IN_ALPHA, OUT_ALPHA_KEEP, tw, th);
            pass(NET_COLOR, IN_RGBA, OUT_COLOR_ALPHA, tw, th);
            texels -= tw * th;
            break;
        }
        texels -= tw * th;
        g_tx += TILE;
        if (g_tx >= (int)g_job->k.w) { g_tx = 0; g_ty += TILE; }
        if (g_ty >= (int)g_job->k.h) {
            HwuEntry *e = g_job;
            if (e->k.opacity && !e->k.world) dots(e);
            ID3D11DeviceContext_GenerateMips(g_ctx, e->srv);
            free(e->rgba);
            e->rgba = NULL;
            e->state = 2;
            g_wait--;
            job_end();
        }
    }
}

void hwu_stats(int *ready, unsigned long long *bytes, int *waiting)
{
    int i, n = 0;
    for (i = 0; i < HWU_N; i++) n += g_e[i].state == 2;
    *ready = n;
    *bytes = g_bytes;
    *waiting = g_wait;
}
