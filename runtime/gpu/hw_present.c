/* Bildausgabe des Hardware-Renderers ueber DXGI-Swapchains (M17), siehe
 * hw_present.h.
 *
 * Threading: Das Immediate-Context gehoert dem GX-Worker (hw_d3d11.c). Die
 * Anzeige zeichnet im Fenster-Thread in einen Deferred Context und fuehrt
 * die Befehlsliste unter hw_lock() mit RestoreContextState = TRUE aus: der
 * Zustand des Renderers bleibt unberuehrt. Present, ResizeBuffers und GDI
 * (Statuszeilen) laufen ebenfalls unter der Sperre.
 *
 * Abbildung Anzeigeflaeche -> Bildschirm: Die Anzeigeflaeche liegt in
 * Gast-Orientierung (Texel (x, y) = Pixel x der Framebuffer-Zeile y), eine
 * Framebuffer-Zeile ist eine Bildschirmspalte, und Pixel x einer Zeile liegt
 * auf Bildschirmzeile rows-1-x (framebuffer.h: address + x*stride +
 * (rows-1-y)*bpp). Bildschirmpixel (X, Y) in interner Aufloesung kommt also
 * aus Texel (rows*s-1-Y, X).
 */
#define COBJMACROS
#include "hw_present.h"
#include "hw_d3d11.h"
#include "vk_d3d.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include "font.h"
#endif

/* IIDs lokal (kein dxguid-Link) */
static const GUID k_iid_dxgi_device =
    {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID k_iid_dxgi_factory2 =
    {0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
static const GUID k_iid_d3d11_texture2d =
    {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};

static const char *k_hlsl_present =
    "cbuffer P : register(b0) { float4 dst; float4 src; uint4 m; };\n"
    "Texture2D<float4> tsrc : register(t0);\n"
    "SamplerState samp : register(s0);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V QuadVS(uint id : SV_VertexID) {\n"
    "  float2 t = float2(id & 1, id >> 1);\n"
    "  V o;\n"
    "  o.pos = float4(lerp(dst.x, dst.z, t.x), lerp(dst.y, dst.w, t.y), 0, 1);\n"
    "  o.uv = lerp(src.xy, src.zw, t);\n"
    "  return o;\n"
    "}\n"
    /* m.x: 0 = Kanvas abtasten (Fenster), Deckkraft m.y, m.z x m.z Proben je
       Pixel (Verkleinern: sonst zaehlen Zeilen ungleich), 5 = ebenso, aber
       vergroessern: Texel bleiben scharf, nur Fensterpixel auf einer
       Texelgrenze mischen nach Flaeche (gerade Faktoren: wie naechster
       Nachbar), 4 = Farbe src, 1 = Anzeigeflaeche (gedreht,
       m.y = rows*s, Ursprung m.zw), 2 = natives CPU-Bild (m.y = s) */
    "float4 QuadPS(V i) : SV_Target {\n"
    "  if (m.x == 3u) return tsrc.Sample(samp, i.uv);\n"
    "  if (m.x == 4u) return src;\n"
    "  if (m.x == 5u) {\n"
    "    float2 n; tsrc.GetDimensions(n.x, n.y);\n"
    "    float2 t = i.uv * n, g = floor(t + 0.5), r = 1.0 / (float2(ddx(i.uv.x), ddy(i.uv.y)) * n);\n"
    "    return float4(tsrc.SampleLevel(samp, (g + clamp((t - g) * r, -0.5, 0.5)) / n, 0).rgb, asfloat(m.y));\n"
    "  }\n"
    "  if (m.x == 0u) {\n"
    "    float2 d = float2(ddx(i.uv.x), ddy(i.uv.y)) / m.z; float3 c = 0;\n"
    "    [loop] for (uint k = 0; k < m.z * m.z; k++)\n"
    "      c += tsrc.SampleLevel(samp, i.uv + d * (float2(k % m.z, k / m.z) + 0.5 - 0.5 * m.z), 0).rgb;\n"
    "    return float4(c / (m.z * m.z), asfloat(m.y));\n"
    "  }\n"
    "  int2 p = int2(i.pos.xy) - int2(m.zw);\n"
    "  if (m.x == 1u) return float4(tsrc.Load(int3((int)m.y - 1 - p.y, p.x, 0)).rgb, 1);\n"
    "  return float4(tsrc.Load(int3(int2(i.pos.xy) / (int)m.y, 0)).rgb, 1);\n"
    "}\n";

typedef struct {
    HWND hwnd;
    IDXGISwapChain1 *sc;
    VkdChain *vk;                       /* statt sc: Ausgabe mit Vulkan */
    ID3D11RenderTargetView *rtv;        /* mit vk nur waehrend eines Bildes, nicht gehalten */
    int w, h;
    int shown;                  /* Vulkan: hat schon ein Bild gezeigt */
} HwpChain;

static int g_on;
static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;      /* Immediate (nur unter hw_lock) */
static ID3D11DeviceContext *g_dc;       /* Deferred (Fenster-Thread) */
static IDXGIFactory2 *g_fac;
static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_ps;
static ID3D11Buffer *g_cb;
static ID3D11SamplerState *g_samp_point, *g_samp_lin;
static ID3D11RasterizerState *g_rs;
static ID3D11BlendState *g_bs;
static ID3D11DepthStencilState *g_dss;
static ID3D11Texture2D *g_canvas;       /* CW*s x CH*s */
static ID3D11RenderTargetView *g_canvas_rtv;
static ID3D11ShaderResourceView *g_canvas_srv;
static ID3D11Texture2D *g_upload;       /* CW x CH, dynamisch */
static ID3D11ShaderResourceView *g_upload_srv;
static unsigned char *g_rgba;
static int g_cw, g_ch, g_s;
static int g_have_frame;
static HwpChain g_chain[2];
static unsigned long long g_n_gpu, g_n_cpu;

/* Statuszeilen (--fps, --debug): per GDI in eine Speicher-Bitmap gezeichnet,
 * nur wenn sich der Text aendert, und als Textur mit Alpha ueber das Bild
 * gelegt. Frueher zeichnete GDI direkt in den Swapchain-Puffer (GetDC);
 * das synchronisierte mit der GPU und hielt hw_lock je Bild ~12 ms, der
 * GX-Worker wartete dann sekundenlang (Einbrueche auf 3-6 Gast-fps). */
#define TXT_W 1024
#define TXT_H 256
static ID3D11Texture2D *g_txt;
static ID3D11ShaderResourceView *g_txt_srv;
static ID3D11BlendState *g_bs_alpha;
static unsigned char *g_txt_rgba;       /* TXT_W x TXT_H RGBA */
static char g_txt_key[2048];
static int g_txt_w, g_txt_h, g_txt_dirty;

/* Optionsmenue ueber dem unteren Bildschirm (hwp_set_overlay). */
static ID3D11Texture2D *g_ovl;
static ID3D11ShaderResourceView *g_ovl_srv;
static int g_ovl_w, g_ovl_h, g_ovl_on, g_ovl_rect[4];
static unsigned g_ovl_serial;

typedef struct { float dst[4]; float src[4]; uint32_t m[4]; } PCb;

static void rel(IUnknown **p)
{
    if (*p) { IUnknown_Release(*p); *p = NULL; }
}
#define REL(x) rel((IUnknown **)&(x))

int hwp_active(void) { return g_on; }

static int create_canvas(void)
{
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)(g_cw * g_s);
    td.Height = (UINT)(g_ch * g_s);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_canvas))) return 0;
    if (FAILED(ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)g_canvas, NULL,
                                                   &g_canvas_rtv))) return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_canvas, NULL,
                                                     &g_canvas_srv))) return 0;
    td.Width = (UINT)g_cw;
    td.Height = (UINT)g_ch;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_upload))) return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_upload, NULL,
                                                     &g_upload_srv))) return 0;
    /* Statuszeilen: DEFAULT + UpdateSubresource nur bei Textaenderung. Eine
       DYNAMIC-Textur muesste auf dem Deferred Context in jeder Befehlsliste
       neu gemappt werden (sonst undefinierter Inhalt). */
    td.Width = TXT_W;
    td.Height = TXT_H;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_txt))) return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_txt, NULL,
                                                     &g_txt_srv))) return 0;
    return 1;
}

int hwp_set_scale(int scale)
{
    int ok, old = hw_scale();
    if (!g_on) return 0;
    hw_set_scale(scale);
    if (hw_scale() == g_s) return 1;
    hw_lock();
    g_s = hw_scale();
    g_have_frame = 0;
    REL(g_txt_srv);
    REL(g_txt);
    REL(g_upload_srv);
    REL(g_upload);
    REL(g_canvas_srv);
    REL(g_canvas_rtv);
    REL(g_canvas);
    ok = create_canvas();
    g_txt_dirty = 1;
    hw_unlock();
    if (!ok && scale != old) {              /* zu wenig Grafikspeicher */
        printf("[present] interne Aufloesung %dx nicht moeglich\n", scale);
        return hwp_set_scale(old);
    }
    printf("[present] interne Aufloesung %dx\n", g_s);
    return ok;
}

void hwp_set_overlay(const uint8_t *rgba, int w, int h, unsigned serial,
                     int x, int y, int cw, int ch)
{
    D3D11_TEXTURE2D_DESC td;
    if (!g_on) return;
    if (rgba == NULL) {
        g_ovl_on = 0;
        return;
    }
    g_ovl_rect[0] = x;
    g_ovl_rect[1] = y;
    g_ovl_rect[2] = cw;
    g_ovl_rect[3] = ch;
    if (g_ovl != NULL && serial == g_ovl_serial) {
        g_ovl_on = 1;
        return;
    }
    hw_lock();
    if (g_ovl == NULL || g_ovl_w != w || g_ovl_h != h) {
        REL(g_ovl_srv);
        REL(g_ovl);
        memset(&td, 0, sizeof(td));
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_ovl)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_ovl, NULL,
                                                         &g_ovl_srv))) {
            REL(g_ovl_srv);
            REL(g_ovl);
        }
        g_ovl_w = w;
        g_ovl_h = h;
    }
    g_ovl_on = g_ovl != NULL;
    if (g_ovl_on) {
        ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_ovl, 0, NULL, rgba,
                                              (UINT)w * 4, 0);
        g_ovl_serial = serial;
    }
    hw_unlock();
}

int hwp_init(int canvas_w, int canvas_h)
{
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *ad = NULL;
    ID3DBlob *vb, *pb;
    D3D11_BUFFER_DESC bd;
    D3D11_SAMPLER_DESC sd;
    D3D11_RASTERIZER_DESC rd;
    D3D11_BLEND_DESC bl;
    D3D11_DEPTH_STENCIL_DESC ds;

    if (g_on) return 1;
    g_dev = (ID3D11Device *)hw_d3d_device();
    g_ctx = (ID3D11DeviceContext *)hw_d3d_context();
    if (!g_dev || !g_ctx) return 0;
    g_cw = canvas_w;
    g_ch = canvas_h;
    g_s = hw_scale();
    if (!vkd_active()) {
        if (FAILED(ID3D11Device_QueryInterface(g_dev, &k_iid_dxgi_device, (void **)&xd))) goto fail;
        if (FAILED(IDXGIDevice_GetAdapter(xd, &ad))) goto fail;
        if (FAILED(IDXGIAdapter_GetParent(ad, &k_iid_dxgi_factory2, (void **)&g_fac))) goto fail;
        REL(ad);
        REL(xd);
    }
    if (FAILED(ID3D11Device_CreateDeferredContext(g_dev, 0, &g_dc))) goto fail;
    vb = (ID3DBlob *)hw_compile_shader(k_hlsl_present, "QuadVS", "vs_5_0");
    pb = (ID3DBlob *)hw_compile_shader(k_hlsl_present, "QuadPS", "ps_5_0");
    if (!vb || !pb) {
        if (vb) ID3D10Blob_Release(vb);
        if (pb) ID3D10Blob_Release(pb);
        goto fail;
    }
    if (FAILED(ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vb),
                                               ID3D10Blob_GetBufferSize(vb), NULL, &g_vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(pb),
                                              ID3D10Blob_GetBufferSize(pb), NULL, &g_ps))) {
        ID3D10Blob_Release(vb);
        ID3D10Blob_Release(pb);
        goto fail;
    }
    ID3D10Blob_Release(vb);
    ID3D10Blob_Release(pb);
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = sizeof(PCb);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_cb))) goto fail;
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &sd, &g_samp_point))) goto fail;
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &sd, &g_samp_lin))) goto fail;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    if (FAILED(ID3D11Device_CreateRasterizerState(g_dev, &rd, &g_rs))) goto fail;
    memset(&bl, 0, sizeof(bl));
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bl, &g_bs))) goto fail;
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bl, &g_bs_alpha))) goto fail;
    memset(&ds, 0, sizeof(ds));
    ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &ds, &g_dss))) goto fail;
    if (!create_canvas()) goto fail;
    g_rgba = (unsigned char *)calloc((size_t)g_cw * (size_t)g_ch, 4);
    if (!g_rgba) goto fail;
    g_txt_rgba = (unsigned char *)calloc((size_t)TXT_W * TXT_H, 4);
    if (!g_txt_rgba) goto fail;
    g_on = 1;
    printf("[present] %s-Swapchain aktiv, interne Aufloesung %dx (%dx%d)\n",
           vkd_active() ? "Vulkan" : "D3D11", g_s,
           g_cw * g_s, g_ch * g_s);
    return 1;
fail:
    REL(ad);
    REL(xd);
    hwp_shutdown();
    printf("[present] Ausgabe ueber die Grafikkarte nicht verfuegbar, GDI-Ausgabe\n");
    return 0;
}

static void chain_free(HwpChain *c)
{
    if (c->vk) {
        vkd_chain_destroy(c->vk);
        c->vk = NULL;
        c->rtv = NULL;
    }
    REL(c->rtv);
    REL(c->sc);
}

void hwp_detach(void *hwnd)
{
    int i;
    for (i = 0; i < 2; i++) {
        HwpChain *c = &g_chain[i];
        if (c->hwnd != (HWND)hwnd || (!c->sc && !c->vk)) continue;
        hw_lock();
        chain_free(c);
        hw_unlock();
        memset(c, 0, sizeof(*c));
    }
}

void hwp_shutdown(void)
{
    int i;
    hw_lock();
    for (i = 0; i < 2; i++) {
        chain_free(&g_chain[i]);
        memset(&g_chain[i], 0, sizeof(g_chain[i]));
    }
    REL(g_ovl_srv);
    REL(g_ovl);
    g_ovl_on = 0;
    REL(g_txt_srv);
    REL(g_txt);
    REL(g_bs_alpha);
    REL(g_upload_srv);
    REL(g_upload);
    REL(g_canvas_srv);
    REL(g_canvas_rtv);
    REL(g_canvas);
    REL(g_dss);
    REL(g_bs);
    REL(g_rs);
    REL(g_samp_lin);
    REL(g_samp_point);
    REL(g_cb);
    REL(g_ps);
    REL(g_vs);
    REL(g_dc);
    REL(g_fac);
    hw_unlock();
    free(g_rgba);
    g_rgba = NULL;
    free(g_txt_rgba);
    g_txt_rgba = NULL;
    g_txt_key[0] = 0;
    g_txt_w = g_txt_h = g_txt_dirty = 0;
    g_on = 0;
    g_have_frame = 0;
}

static void set_cb(const PCb *p)
{
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_dc, (ID3D11Resource *)g_cb, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        memcpy(map.pData, p, sizeof(*p));
        ID3D11DeviceContext_Unmap(g_dc, (ID3D11Resource *)g_cb, 0);
    }
}

/* Gemeinsamer Zustand im Deferred Context (ist nach FinishCommandList leer). */
static void dc_setup(ID3D11RenderTargetView *rtv, int w, int h)
{
    D3D11_VIEWPORT vp;
    memset(&vp, 0, sizeof(vp));
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_OMSetRenderTargets(g_dc, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_dc, 1, &vp);
    ID3D11DeviceContext_RSSetState(g_dc, g_rs);
    ID3D11DeviceContext_OMSetBlendState(g_dc, g_bs, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(g_dc, g_dss, 0);
    ID3D11DeviceContext_IASetInputLayout(g_dc, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_dc, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_VSSetShader(g_dc, g_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_dc, g_ps, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(g_dc, 0, 1, &g_cb);
    ID3D11DeviceContext_PSSetConstantBuffers(g_dc, 0, 1, &g_cb);
}

/* Rechteck (Pixel x,y,w,h im Ziel tw x th) als NDC. */
static void ndc_rect(float out[4], double x, double y, double w, double h, int tw, int th)
{
    out[0] = (float)(x / tw * 2.0 - 1.0);
    out[1] = (float)(1.0 - y / th * 2.0);
    out[2] = (float)((x + w) / tw * 2.0 - 1.0);
    out[3] = (float)(1.0 - (y + h) / th * 2.0);
}

/* Einfarbiges Rechteck (Rahmen), unter dc_setup mit g_bs_alpha. */
static void fill_rect(int x, int y, int w, int h, int cw, int ch, const float color[4])
{
    PCb cb;
    memset(&cb, 0, sizeof(cb));
    ndc_rect(cb.dst, x, y, w, h, cw, ch);
    memcpy(cb.src, color, sizeof(cb.src));
    cb.m[0] = 4u;
    set_cb(&cb);
    ID3D11DeviceContext_Draw(g_dc, 4, 0);
}

static void dc_execute(void)
{
    ID3D11CommandList *cl = NULL;
    if (SUCCEEDED(ID3D11DeviceContext_FinishCommandList(g_dc, FALSE, &cl)) && cl) {
        ID3D11DeviceContext_ExecuteCommandList(g_ctx, cl, TRUE);
        ID3D11CommandList_Release(cl);
    }
}

/* Zwischenbilder: Zeitlage je Bildschirm. */
static int g_sub, g_nsub = 1;
static struct { unsigned long long serial; int since, gap, last; } g_ph[2];
static unsigned long long g_shown;

void hwp_set_sub(int sub, int nsub) { g_sub = sub; g_nsub = nsub < 1 ? 1 : nsub; }
unsigned long long hwp_shown(void) { return g_shown; }

/* Bild i jetzt: srv selbst oder ein Zwischenbild davor. */
static ID3D11ShaderResourceView *phase_pick(int i, ID3D11ShaderResourceView *srv)
{
    unsigned long long serial = 0;
    ID3D11ShaderResourceView *m = NULL;
    int n = hw_interp(), j = n;
    hw_display_mid(srv, -1, &serial);
    if (g_sub == 0) {
        if (serial != g_ph[i].serial) {
            /* 1 = 60, 2 = 30, 3 = 20 Bilder/s; nach einer Pause wie 30 */
            g_ph[i].gap = g_ph[i].since < 1 ? 1 : g_ph[i].since > 3 ? 2 : g_ph[i].since;
            g_ph[i].since = 0;
            g_ph[i].serial = serial;
            g_ph[i].last = -1;
        }
        g_ph[i].since++;
    }
    if (n > 0 && serial != 0ull) {
        float p = ((float)(g_ph[i].since - 1) + (float)(g_sub + 1) / (float)g_nsub) /
                  (float)(g_ph[i].gap < 1 ? 1 : g_ph[i].gap);
        j = (int)(p * (float)(n + 1) + 0.5f) - 1;
        if (j < 0) j = 0;
        if (j < n) m = (ID3D11ShaderResourceView *)hw_display_mid(srv, j, &serial);
        else j = n;
    }
    if (i == 0 && j != g_ph[i].last) g_shown++;
    g_ph[i].last = j;
    return m ? m : srv;
}

int hwp_frame(const unsigned char *mem, size_t mem_size, const HwpScreen scr[2],
              const uint8_t *rgb, int need_gpu)
{
    ID3D11ShaderResourceView *srv[2] = { NULL, NULL };
    int i, need_cpu = 0, W = g_cw * g_s, H = g_ch * g_s;
    PCb cb;
    if (!g_on) return 0;
    hw_lock();
    /* need_gpu: Bildschirme, die main.c nicht dekodiert hat (ausstehender
       GPU-Transfer); ohne GPU-Flaeche nichts zeichnen, der Aufrufer dekodiert
       und ruft erneut. */
    for (i = 0; i < 2; i++) {
        const HwpScreen *s = &scr[i];
        int tw = 0, th = 0;
        void *v = NULL;
        if (!(need_gpu & (1 << i))) continue;
        if (s->valid && s->address != 0u && (size_t)s->address < mem_size)
            v = hw_display_lookup(mem + s->address, s->stride, s->format, s->columns,
                                  s->rows, &tw, &th);
        if (v == NULL || tw != s->rows * g_s || th < s->columns * g_s) {
            hw_unlock();
            return 1 << i;
        }
    }
    for (i = 0; i < 2; i++) {
        const HwpScreen *s = &scr[i];
        int tw = 0, th = 0;
        if (s->valid && s->address != 0u && (size_t)s->address < mem_size)
            srv[i] = (ID3D11ShaderResourceView *)hw_display_lookup(
                mem + s->address, s->stride, s->format, s->columns, s->rows, &tw, &th);
        if (srv[i] && (tw != s->rows * g_s || th < s->columns * g_s)) srv[i] = NULL;
        if (srv[i]) srv[i] = phase_pick(i, srv[i]);
        if (srv[i]) g_n_gpu++;
        else { g_n_cpu++; need_cpu = 1; }
    }
    dc_setup(g_canvas_rtv, W, H);
    memset(&cb, 0, sizeof(cb));
    if (need_cpu) {
        /* Natives CPU-Bild (identisch zum Software-Pfad) vergroessert. */
        D3D11_MAPPED_SUBRESOURCE map;
        int x, y;
        for (y = 0; y < g_ch; y++) {
            const uint8_t *sp = rgb + (size_t)y * g_cw * 3;
            unsigned char *dp = g_rgba + (size_t)y * g_cw * 4;
            for (x = 0; x < g_cw; x++) {
                dp[x * 4 + 0] = sp[x * 3 + 0];
                dp[x * 4 + 1] = sp[x * 3 + 1];
                dp[x * 4 + 2] = sp[x * 3 + 2];
                dp[x * 4 + 3] = 255;
            }
        }
        if (SUCCEEDED(ID3D11DeviceContext_Map(g_dc, (ID3D11Resource *)g_upload, 0,
                                              D3D11_MAP_WRITE_DISCARD, 0, &map))) {
            for (y = 0; y < g_ch; y++)
                memcpy((unsigned char *)map.pData + (size_t)y * map.RowPitch,
                       g_rgba + (size_t)y * g_cw * 4, (size_t)g_cw * 4);
            ID3D11DeviceContext_Unmap(g_dc, (ID3D11Resource *)g_upload, 0);
        }
        ndc_rect(cb.dst, 0, 0, W, H, W, H);
        cb.m[0] = 2u;
        cb.m[1] = (uint32_t)g_s;
        set_cb(&cb);
        ID3D11DeviceContext_PSSetShaderResources(g_dc, 0, 1, &g_upload_srv);
        ID3D11DeviceContext_Draw(g_dc, 4, 0);
    } else {
        static const float black[4] = { 0, 0, 0, 1 };
        ID3D11DeviceContext_ClearRenderTargetView(g_dc, g_canvas_rtv, black);
    }
    for (i = 0; i < 2; i++) {
        const HwpScreen *s = &scr[i];
        if (!srv[i]) continue;
        ndc_rect(cb.dst, s->dx * g_s, s->dy * g_s, s->columns * g_s, s->rows * g_s, W, H);
        cb.m[0] = 1u;
        cb.m[1] = (uint32_t)(s->rows * g_s);
        cb.m[2] = (uint32_t)(s->dx * g_s);
        cb.m[3] = (uint32_t)(s->dy * g_s);
        set_cb(&cb);
        ID3D11DeviceContext_PSSetShaderResources(g_dc, 0, 1, &srv[i]);
        ID3D11DeviceContext_Draw(g_dc, 4, 0);
    }
    dc_execute();
    g_have_frame = 1;
    hw_unlock();
    return 0;
}

/* Vulkan: Kette zum Fenster mit dem naechsten freien Bild. Ist gerade keins
 * frei, wird die Sperre zwischen den Versuchen freigegeben (wie Present in
 * hwp_present). */
static HwpChain *chain_vk(HWND hwnd, int cw, int ch)
{
    HwpChain *c = NULL;
    for (int k = 0; k < 2; k++)
        if (g_chain[k].vk && vkd_chain_dead(g_chain[k].vk)) {
            chain_free(&g_chain[k]);
            memset(&g_chain[k], 0, sizeof(g_chain[k]));
        }
    int i, again, tries;
    for (i = 0; i < 2; i++)
        if (g_chain[i].vk && g_chain[i].hwnd == hwnd) c = &g_chain[i];
    if (c == NULL) {
        for (i = 0; i < 2; i++)
            if (!g_chain[i].vk) { c = &g_chain[i]; break; }
        if (c == NULL || (c->vk = vkd_chain_create(hwnd)) == NULL) return NULL;
        c->hwnd = hwnd;
    }
    for (tries = 0; tries < 500; tries++) {
        VkdChain *vk = c->vk;
        c->rtv = vkd_chain_begin(vk, cw, ch, &again);
        if (c->rtv) return c;
        if (!again) return NULL;
        hw_unlock();
        Sleep(tries < 20 ? 0 : 1);
        hw_lock();
        if (!g_on || c->vk != vk) return NULL;      /* Kette abgebaut */
    }
    return NULL;
}

static HwpChain *chain_for(HWND hwnd, int cw, int ch)
{
    HwpChain *c = NULL;
    int i;
    for (i = 0; i < 2; i++)
        if (g_chain[i].sc && g_chain[i].hwnd == hwnd) c = &g_chain[i];
    if (c == NULL) {
        DXGI_SWAP_CHAIN_DESC1 d;
        for (i = 0; i < 2; i++)
            if (!g_chain[i].sc) { c = &g_chain[i]; break; }
        if (c == NULL) return NULL;
        memset(&d, 0, sizeof(d));
        d.Width = (UINT)cw;
        d.Height = (UINT)ch;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.Scaling = DXGI_SCALING_NONE;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(IDXGIFactory2_CreateSwapChainForHwnd(g_fac, (IUnknown *)g_dev, hwnd, &d,
                                                         NULL, NULL, &c->sc))) {
            d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            if (FAILED(IDXGIFactory2_CreateSwapChainForHwnd(g_fac, (IUnknown *)g_dev, hwnd,
                                                             &d, NULL, NULL, &c->sc))) {
                c->sc = NULL;
                return NULL;
            }
        }
        IDXGIFactory2_MakeWindowAssociation(g_fac, hwnd, DXGI_MWA_NO_ALT_ENTER);
        c->hwnd = hwnd;
        c->w = cw;
        c->h = ch;
    } else if (c->w != cw || c->h != ch) {
        REL(c->rtv);
        if (FAILED(IDXGISwapChain1_ResizeBuffers(c->sc, 0, (UINT)cw, (UINT)ch,
                                                 DXGI_FORMAT_UNKNOWN, 0)))
            return NULL;
        c->w = cw;
        c->h = ch;
    }
    if (!c->rtv) {
        ID3D11Texture2D *bb = NULL;
        if (FAILED(IDXGISwapChain1_GetBuffer(c->sc, 0, &k_iid_d3d11_texture2d, (void **)&bb)))
            return NULL;
        if (FAILED(ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)bb, NULL,
                                                       &c->rtv)))
            c->rtv = NULL;
        ID3D11Texture2D_Release(bb);
        if (!c->rtv) return NULL;
    }
    return c;
}

/* Diagnose (HLE_GTIME): alle 5 s Zeit unter der Sperre in hwp_present,
 * getrennt nach GDI-Statuszeilen und Present, plus laengster Einzelaufruf. */
static int pd_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HLE_GTIME");
        on = (e && *e && *e != '0') || getenv("HLE_GXSTAT") != NULL;
    }
    return on;
}

static unsigned long long pd_now_us(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (f.QuadPart == 0) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (unsigned long long)(c.QuadPart / f.QuadPart) * 1000000ull +
           (unsigned long long)(c.QuadPart % f.QuadPart) * 1000000ull / (unsigned long long)f.QuadPart;
}

static void pd_report(unsigned long long held, unsigned long long pres)
{
    static unsigned long long t0, n, s_held, s_pres, mx;
    unsigned long long now = pd_now_us();
    if (t0 == 0ull) t0 = now;
    n++; s_held += held; s_pres += pres;
    if (held > mx) mx = held;
    if (now - t0 >= 5000000ull) {
        printf("[present] n=%llu sperre_ms=%llu present_ms=%llu max_ms=%llu\n",
               n, s_held / 1000ull, s_pres / 1000ull, mx / 1000ull);
        fflush(stdout);
        t0 = now; n = s_held = s_pres = mx = 0ull;
    }
}

/* Die Zeilen nach g_txt_rgba: Weiss mit schwarzem Schatten; *w = Breite. */
#ifdef _WIN32
static int txt_draw(const char *const *lines, int nlines, int h, int *w)
{
    int i, x, y;
    HDC dc;
    HBITMAP bm;
    HGDIOBJ old_bm, old_font;
    BITMAPINFO bi;
    uint32_t *px = NULL;
    dc = CreateCompatibleDC(NULL);
    if (dc == NULL) return 0;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = TXT_W;
    bi.bmiHeader.biHeight = -TXT_H;         /* von oben nach unten */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    if (bm == NULL || px == NULL) {
        if (bm) DeleteObject(bm);
        DeleteDC(dc);
        return 0;
    }
    old_bm = SelectObject(dc, bm);
    old_font = SelectObject(dc, GetStockObject(SYSTEM_FONT));
    memset(px, 0, (size_t)TXT_W * TXT_H * 4);
    SetBkMode(dc, TRANSPARENT);
    /* Schatten blau, Text rot markieren; danach in Weiss/Schwarz mit Alpha. */
    SetTextColor(dc, RGB(0, 0, 255));
    for (i = 0; i < nlines; i++)
        if (lines[i]) TextOutA(dc, 1, 1 + i * 16, lines[i], (int)strlen(lines[i]));
    SetTextColor(dc, RGB(255, 0, 0));
    for (i = 0; i < nlines; i++) {
        SIZE sz;
        if (!lines[i]) continue;
        TextOutA(dc, 0, i * 16, lines[i], (int)strlen(lines[i]));
        if (GetTextExtentPoint32A(dc, lines[i], (int)strlen(lines[i]), &sz) && sz.cx + 1 > *w)
            *w = sz.cx + 1;
    }
    GdiFlush();
    for (y = 0; y < h; y++)
        for (x = 0; x < TXT_W; x++) {
            uint32_t p = px[(size_t)y * TXT_W + x];      /* BGRA */
            unsigned char *d = g_txt_rgba + ((size_t)y * TXT_W + x) * 4;
            unsigned char v = 0, a = 0;
            if (((p >> 16) & 255u) >= 128u) { v = 255; a = 255; }
            else if ((p & 255u) >= 128u) { v = 0; a = 255; }
            d[0] = d[1] = d[2] = v;
            d[3] = a;
        }
    SelectObject(dc, old_font);
    SelectObject(dc, old_bm);
    DeleteObject(bm);
    DeleteDC(dc);
    return 1;
}
#else
static int txt_draw(const char *const *lines, int nlines, int h, int *w)
{
    static Font *font;
    static int tried;
    uint8_t *cov = (uint8_t *)calloc(TXT_W, TXT_H);
    int i, x, y;
    if (!tried) { tried = 1; font = font_open("DejaVu Sans", 1); }
    if (!font || !cov) { free(cov); return 0; }
    for (i = 0; i < nlines; i++) {
        wchar_t t[256];
        int e;
        if (!lines[i] || MultiByteToWideChar(CP_UTF8, 0, lines[i], -1, t, 256) <= 0) continue;
        font_draw(font, 13.0f, t, 0.0f, (float)(i * 16), cov, TXT_W, TXT_H);
        e = (int)font_width(font, 13.0f, t) + 2;
        if (e > *w) *w = e;
    }
    for (y = 0; y < h; y++)
        for (x = 0; x < TXT_W; x++) {
            unsigned char *d = g_txt_rgba + ((size_t)y * TXT_W + (size_t)x) * 4;
            int v = cov[y * TXT_W + x] >= 110, sh = x > 0 && y > 0 && cov[(y - 1) * TXT_W + x - 1] >= 110;
            d[0] = d[1] = d[2] = v ? 255 : 0;
            d[3] = v || sh ? 255 : 0;
        }
    free(cov);
    return 1;
}
#endif

/* Statuszeilen in g_txt_rgba zeichnen (Fenster-Thread, ohne hw_lock), nur
 * wenn sich der Text geaendert hat. Systemschrift wie bisher, schwarzer
 * Schatten 1 Pixel nach rechts unten. */
static void txt_render(const char *const *lines, int nlines)
{
    char key[sizeof(g_txt_key)];
    size_t k = 0;
    int i, w = 0, h;
    for (i = 0; i < nlines; i++) {
        const char *l = lines[i] ? lines[i] : "";
        size_t n = strlen(l);
        if (k + n + 2 >= sizeof(key)) break;
        memcpy(key + k, l, n);
        k += n;
        key[k++] = '\n';
    }
    key[k] = 0;
    if (g_txt_rgba == NULL || strcmp(key, g_txt_key) == 0) return;
    g_txt_w = 0;                /* bis zum Erfolg ausgeblendet; Schluessel erst
                                   danach setzen, damit ein GDI-Fehler erneut
                                   versucht wird */
    h = nlines * 16 + 1;
    if (h > TXT_H) h = TXT_H;
    if (!txt_draw(lines, nlines, h, &w)) return;
    g_txt_w = w > TXT_W ? TXT_W : w;
    g_txt_h = h;
    g_txt_dirty = 1;
    memcpy(g_txt_key, key, k + 1);
}

int hwp_present(void *hwnd, int cw, int ch, const HwpView *views, int nviews,
                const char *const *lines, int nlines)
{
    static const float black[4] = { 0, 0, 0, 1 };
    HwpChain *c;
    PCb cb;
    int ok = 0, k;
    unsigned long long t_lock = 0, t_pres = 0, t;
    if (!g_on || hwnd == NULL || cw <= 0 || ch <= 0) return 0;
    if (nlines > 0) txt_render(lines, nlines);
    hw_lock();
    if (pd_on()) t_lock = pd_now_us();
    c = vkd_active() ? chain_vk((HWND)hwnd, cw, ch) : chain_for((HWND)hwnd, cw, ch);
    if (c == NULL) {
        /* Vulkan: verdeckt, minimiert oder gerade umgebaut gibt es kein Bild.
           Das Bild entfaellt, die Kette bleibt. Nur wenn Vulkan dauerhaft
           ausfaellt oder nie ein Bild kam, zeichnet der Aufrufer selbst. */
        for (k = 0; vkd_active() && !vkd_lost() && k < 2; k++)
            if (g_chain[k].vk && g_chain[k].hwnd == (HWND)hwnd) ok = g_chain[k].shown;
        goto out;
    }
    dc_setup(c->rtv, cw, ch);
    ID3D11DeviceContext_ClearRenderTargetView(g_dc, c->rtv, black);
    for (k = 0; g_have_frame && k < nviews; k++) {
        int dst_x = views[k].dst_x, dst_y = views[k].dst_y;
        int dst_w = views[k].dst_w, dst_h = views[k].dst_h;
        int src_x = views[k].src_x, src_y = views[k].src_y;
        int src_w = views[k].src_w, src_h = views[k].src_h;
        if (src_w <= 0 || src_h <= 0) continue;
        double ratio = (double)dst_w / ((double)src_w * g_s);
        memset(&cb, 0, sizeof(cb));
        ndc_rect(cb.dst, dst_x, dst_y, dst_w, dst_h, cw, ch);
        cb.src[0] = (float)src_x / (float)g_cw;
        cb.src[1] = (float)src_y / (float)g_ch;
        cb.src[2] = (float)(src_x + src_w) / (float)g_cw;
        cb.src[3] = (float)(src_y + src_h) / (float)g_ch;
        cb.m[0] = ratio < 1.0 ? 0u : 5u;
        memcpy(&cb.m[1], &views[k].alpha, sizeof(float));
        cb.m[2] = 1u;
        while (cb.m[2] < 8u && ratio * cb.m[2] < 1.0) cb.m[2]++;
        ID3D11DeviceContext_OMSetBlendState(g_dc, views[k].alpha < 1.0f ? g_bs_alpha : g_bs,
                                            NULL, 0xFFFFFFFFu);
        set_cb(&cb);
        ID3D11DeviceContext_PSSetSamplers(g_dc, 0, 1, &g_samp_lin);
        ID3D11DeviceContext_PSSetShaderResources(g_dc, 0, 1, &g_canvas_srv);
        ID3D11DeviceContext_Draw(g_dc, 4, 0);
        if (views[k].frame) {
            const float col[4] = { 0.1f, 0.07f, 0.05f, 0.85f * views[k].alpha };
            int t = (dst_h + 150) / 200;            /* 1 bis wenige Pixel */
            if (t < 1) t = 1;
            ID3D11DeviceContext_OMSetBlendState(g_dc, g_bs_alpha, NULL, 0xFFFFFFFFu);
            fill_rect(dst_x - t, dst_y - t, dst_w + 2 * t, t, cw, ch, col);
            fill_rect(dst_x - t, dst_y + dst_h, dst_w + 2 * t, t, cw, ch, col);
            fill_rect(dst_x - t, dst_y, t, dst_h, cw, ch, col);
            fill_rect(dst_x + dst_w, dst_y, t, dst_h, cw, ch, col);
        }
    }
    for (k = 0; g_have_frame && g_ovl_on && k < nviews; k++) {
        const HwpView *v = &views[k];
        double sx = (double)v->dst_w / v->src_w, sy = (double)v->dst_h / v->src_h;
        if (!v->overlay) continue;
        if (g_ovl_rect[0] < v->src_x || g_ovl_rect[1] < v->src_y ||
            g_ovl_rect[0] + g_ovl_rect[2] > v->src_x + v->src_w ||
            g_ovl_rect[1] + g_ovl_rect[3] > v->src_y + v->src_h) continue;
        memset(&cb, 0, sizeof(cb));
        ndc_rect(cb.dst, v->dst_x + (g_ovl_rect[0] - v->src_x) * sx,
                 v->dst_y + (g_ovl_rect[1] - v->src_y) * sy,
                 g_ovl_rect[2] * sx, g_ovl_rect[3] * sy, cw, ch);
        cb.src[2] = cb.src[3] = 1.0f;
        cb.m[0] = 3u;
        set_cb(&cb);
        ID3D11DeviceContext_OMSetBlendState(g_dc, g_bs_alpha, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_PSSetSamplers(g_dc, 0, 1, &g_samp_lin);
        ID3D11DeviceContext_PSSetShaderResources(g_dc, 0, 1, &g_ovl_srv);
        ID3D11DeviceContext_Draw(g_dc, 4, 0);
    }
    if (nlines > 0 && g_txt_w > 0) {
        if (g_txt_dirty) {
            ID3D11DeviceContext_UpdateSubresource(g_dc, (ID3D11Resource *)g_txt, 0, NULL,
                                                  g_txt_rgba, TXT_W * 4, 0);
            g_txt_dirty = 0;
        }
        memset(&cb, 0, sizeof(cb));
        ndc_rect(cb.dst, 8, 8, g_txt_w, g_txt_h, cw, ch);
        cb.src[2] = (float)g_txt_w / (float)TXT_W;
        cb.src[3] = (float)g_txt_h / (float)TXT_H;
        cb.m[0] = 3u;
        set_cb(&cb);
        ID3D11DeviceContext_OMSetBlendState(g_dc, g_bs_alpha, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_PSSetSamplers(g_dc, 0, 1, &g_samp_point);
        ID3D11DeviceContext_PSSetShaderResources(g_dc, 0, 1, &g_txt_srv);
        ID3D11DeviceContext_Draw(g_dc, 4, 0);
    }
    dc_execute();
    t = pd_on() ? pd_now_us() : 0;
    if (c->vk) {
        c->rtv = NULL;
        ok = vkd_chain_present(c->vk);
        if (ok) c->shown = 1;
        else ok = c->shown && !vkd_lost();
        if (pd_on()) t_pres = pd_now_us() - t;
    } else {
        /* Arbeitspaket 12: Present blockiert, solange die GPU mit der
           Warteschlange im Rueckstand ist (gemessen bis ~140-210 ms am
           Stueck). Unter hw_lock stand dann auch der GX-Worker. Deshalb
           ohne Warten versuchen und die Sperre zwischen den Versuchen
           freigeben; die Bildinhalte sind schon in den Puffer kopiert
           (dc_execute), andere Befehle dazwischen aendern ihn nicht. Wird
           die Kette dabei abgebaut (hwp_detach), entfaellt das Bild. Nach
           ~0,5 s wartet Present wie bisher. */
        IDXGISwapChain1 *sc = c->sc;
        HRESULT hr;
        int tries = 0;
        unsigned long long t_free = 0;
        IDXGISwapChain1_AddRef(sc);
        for (;;) {
            unsigned long long t0;
            hr = IDXGISwapChain1_Present(sc, 0, DXGI_PRESENT_DO_NOT_WAIT);
            if (hr != DXGI_ERROR_WAS_STILL_DRAWING || ++tries > 500) break;
            t0 = pd_on() ? pd_now_us() : 0;
            hw_unlock();
            Sleep(tries < 20 ? 0 : 1);
            hw_lock();
            if (t0) t_free += pd_now_us() - t0;
            if (c->sc != sc) break;             /* Kette abgebaut */
        }
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && c->sc == sc)
            hr = IDXGISwapChain1_Present(sc, 0, 0);
        ok = SUCCEEDED(hr) && c->sc == sc;
        IDXGISwapChain1_Release(sc);
        if (pd_on()) {
            t_pres = pd_now_us() - t - t_free;
            t_lock += t_free;                   /* nur gehaltene Zeit melden */
        }
    }
out:
    if (pd_on() && t_lock) pd_report(pd_now_us() - t_lock, t_pres);
    hw_unlock();
    return ok;
}

int hwp_save_bmp(const char *path)
{
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *st = NULL;
    D3D11_MAPPED_SUBRESOURCE map;
    FILE *f;
    int W = g_cw * g_s, H = g_ch * g_s, x, y, ok = 0;
    unsigned char hdr[54];
    int row = (W * 3 + 3) & ~3, total = 54 + row * H, off = 54, ih = 40;
    short planes = 1, bpp = 24;
    unsigned char *line;
    if (!g_on || !g_have_frame) return 0;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)W; td.Height = (UINT)H; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    line = (unsigned char *)calloc((size_t)row, 1);
    if (!line) return 0;
    hw_lock();
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &st))) {
        ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)st, (ID3D11Resource *)g_canvas);
        if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0,
                                              &map))) {
            f = fopen(path, "wb");
            if (f) {
                int data = row * H;
                memset(hdr, 0, sizeof(hdr));
                hdr[0] = 'B'; hdr[1] = 'M';
                memcpy(hdr + 2, &total, 4);
                memcpy(hdr + 10, &off, 4);
                memcpy(hdr + 14, &ih, 4);
                memcpy(hdr + 18, &W, 4);
                memcpy(hdr + 22, &H, 4);
                memcpy(hdr + 26, &planes, 2);
                memcpy(hdr + 28, &bpp, 2);
                memcpy(hdr + 34, &data, 4);
                fwrite(hdr, 1, 54, f);
                for (y = H - 1; y >= 0; y--) {
                    const unsigned char *sp = (const unsigned char *)map.pData +
                                              (size_t)y * map.RowPitch;
                    for (x = 0; x < W; x++) {
                        line[x * 3 + 0] = sp[x * 4 + 2];
                        line[x * 3 + 1] = sp[x * 4 + 1];
                        line[x * 3 + 2] = sp[x * 4 + 0];
                    }
                    fwrite(line, 1, (size_t)row, f);
                }
                fclose(f);
                ok = 1;
            }
            ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)st, 0);
        }
        ID3D11Texture2D_Release(st);
    }
    hw_unlock();
    free(line);
    return ok;
}

void hwp_stats(unsigned long long *gpu_screens, unsigned long long *cpu_screens)
{
    if (gpu_screens) *gpu_screens = g_n_gpu;
    if (cpu_screens) *cpu_screens = g_n_cpu;
}
