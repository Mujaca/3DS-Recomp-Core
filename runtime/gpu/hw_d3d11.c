/* D3D11-Rasterizer fuer die PICA-Fragment-Pipeline.
 *
 * Nur Rasterisierung + Fragment-Pipeline liegen auf der Host-GPU; Vertex- und
 * Geometry-Shader bleiben der CPU-Interpreter in runtime/gpu/gpu.c. Das Modul
 * ist eine schmale Schnittstelle (hw_d3d11.h); runtime/main.c aktiviert es
 * standardmaessig (M17), `--renderer soft` erzeugt kein Device.
 *
 * Umfang:
 *   - Clip-Space-Dreiecke mit POSITION + PrimaryColor + TEXCOORD0..2
 *   - Viewport, Scissor (Include), Tiefentest/-schreiben, Alpha-Test
 *   - Farbziele RGBA8/RGB8/RGB5A1/RGB565/RGBA4 in PICA-Kachelung
 *   - Tiefenziele D16/D24/D24S8 in PICA-Kachelung
 *   - Texturen (Einheit 0..2, Typ 2D/Disabled): alle PICA-Formate werden mit
 *     dem Software-Dekoder (gpu_pica_decode_texel, inkl. ETC1/ETC1A4) nach
 *     RGBA8 dekodiert und hochgeladen. Cache mit bis zu 32 Texturen (LRU),
 *     Schluessel (Adresse, Format, Breite/Hoehe, Groesse); Inhalt per
 *     FNV-1a einmal pro Kommandoliste je Textur sowie nach GX-Schreib-
 *     zugriffen in den Bereich bzw. HW-Rueckschreiben (Generation).
 *   - Wrap/Border wie p_wrap_coord, Nearest und Linear (PICA-Filterbits).
 *   - TEV: ein Uber-Pixel-Shader interpretiert die 6 Stufen aus einem
 *     Constant Buffer (Quellen, Modifier, Kombinierer inkl. Dot3, Skalierung,
 *     Combiner-Buffer) mit derselben Integer-Semantik wie p_tev.
 *   - Output-Merger 0x100..0x107: Blending (alle Faktoren/Gleichungen),
 *     LogicOp, Alpha-Test, Schreibmasken. Blending laeuft native ueber
 *     D3D11-BlendStates; Mischfaelle (Konstantfarbe+Konstantalpha in einem
 *     Draw, Min/Max mit Faktoren) und LogicOp werden im Pixelshader gegen
 *     eine Kopie des Ziels gerechnet (exakt wie sw_framebuffer.cpp).
 *   - Stencil 0x105/0x106 ueber D3D11-DepthStencilState (D24S8).
 *   - Fog 0xE0/0xE1/0xE8..0xEF wie WriteFog im Software-Pfad.
 *   - Fragment-Lighting 0x140..0x1D9 im Pixelshader (light_frag), Schritt
 *     fuer Schritt wie p_compute_fragments (Azahar sw_lighting.cpp
 *     ComputeFragmentsColors): bis 8 Lichter, alle 24 LUTs (Wert+Differenz
 *     als Buffer<float2>, nur geaenderte Zeilen werden hochgeladen),
 *     Abs/Skalierung/Eingaenge 0x1D0..0x1D2, Bump-/Tangenten-Modi,
 *     Clamp-Highlights, Geometriefaktoren, Schatten, Fresnel.
 *     Quaternion/View/tc0_w interpoliert D3D perspektivkorrekt.
 * Tiefen-/Stencilziel wird aus dem Gastpuffer geladen und beim Flush
 * zurueckgeschrieben (D16/D24/D24S8).
 * Noch nicht enthalten: W-Buffer, prozedurale Textur,
 * Cube-/Shadow-/Projection-Texturen. gpu.c nutzt den Hardware-Pfad nur, wenn
 * der Draw-Zustand dazu passt, sonst bleibt der Software-Pfad aktiv.
 */
#define COBJMACROS
#include "hw_d3d11.h"
#include "hw_upscale.h"
#include "texpack.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "vk_d3d.h"

/* d3d11.dll/d3dcompiler_47.dll werden erst mit dem HW-Renderer geladen, damit
   der Software-Pfad ohne diese DLLs startet. */
typedef HRESULT (WINAPI *HwD3D11CreateDeviceFn)(
    IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
    const D3D_FEATURE_LEVEL *, UINT, UINT,
    ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (WINAPI *HwD3DCompileFn)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

static HMODULE g_d3d11_dll, g_d3dcompiler_dll;
static HwD3D11CreateDeviceFn g_pfn_d3d11_create;
static HwD3DCompileFn g_pfn_d3d_compile;

static void hw_release_dlls(void)
{
    if (g_d3dcompiler_dll) { FreeLibrary(g_d3dcompiler_dll); g_d3dcompiler_dll = NULL; }
    if (g_d3d11_dll) { FreeLibrary(g_d3d11_dll); g_d3d11_dll = NULL; }
    g_pfn_d3d11_create = NULL;
    g_pfn_d3d_compile = NULL;
}

static int hw_load_dlls(void)
{
    if (g_pfn_d3d11_create && g_pfn_d3d_compile) return 1;
    g_d3d11_dll = LoadLibraryA("d3d11.dll");
    g_d3dcompiler_dll = LoadLibraryA("d3dcompiler_47.dll");
    if (g_d3d11_dll)
        g_pfn_d3d11_create = (HwD3D11CreateDeviceFn)(void *)
            GetProcAddress(g_d3d11_dll, "D3D11CreateDevice");
    if (g_d3dcompiler_dll)
        g_pfn_d3d_compile = (HwD3DCompileFn)(void *)
            GetProcAddress(g_d3dcompiler_dll, "D3DCompile");
    if (!g_pfn_d3d11_create || !g_pfn_d3d_compile) {
        fprintf(stderr, "[hw] d3d11.dll/d3dcompiler_47.dll nicht verfuegbar\n");
        hw_release_dlls();
        return 0;
    }
    return 1;
}

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_ps;
static ID3D11InputLayout *g_layout;
/* Zwischenbilder (hw_set_interp): eigener Vertex-Shader mit der Lage im
 * vorigen Bild, Anteil in g_mid_cb. */
static ID3D11VertexShader *g_vs_mid;
static ID3D11VertexShader *g_vs_fz[2];   /* HW_FIXZ: neues Bild, Zwischenbilder */
static ID3D11RasterizerState *g_rs_fz;   /* wie g_rs, Tiefe klemmen statt schneiden */
static ID3D11Buffer *g_fz_cb;
static float g_fz_v[2];
static int g_fz_ok;
static float g_bs_bf[4];                 /* Mischkonstante zu g_bs */
static ID3D11InputLayout *g_layout_mid;
static ID3D11Buffer *g_mid_cb[HW_INTERP_MAX];
static int g_mid_n, g_mid_cb_n = -1;
#define HW_MIDX_CAP 6144
static HwVertex g_midx[HW_MIDX_CAP];    /* hw_triangle_mid, Teil des Batches */
static int g_midx_n;
static ID3D11Buffer *g_cb;
static ID3D11Buffer *g_lcb;                 /* Lighting-Constant-Buffer (b1) */
static ID3D11Buffer *g_lut_buf;             /* 24 x 256 float2 (t4) */
static ID3D11ShaderResourceView *g_lut_srv;
static float g_lut_cpu[24][256][2];         /* Stand des GPU-Buffers */
static uint32_t g_lut_gen_seen;
static uint32_t g_lut_rowgen_seen[24];
static int g_lut_valid;

/* Layout exakt wie cbuffer LightCB in k_hlsl (69 x 16 Byte). */
typedef struct {
    uint32_t cfg[4];
    float gal[4];
    uint32_t in[4];
    float scl[8];
    float pos[8][4];
    float spot[8][4];
    float spec0[8][4];
    float spec1[8][4];
    float diff[8][4];
    float amb[8][4];
    float dist[8][4];
    uint32_t flag[8][4];
} LightCbData;

static LightCbData g_lcb_last;
static int g_lcb_valid;

/* ---- Dreiecks-Batching -------------------------------------------------
 * gpu.c uebergibt jedes geclippte Dreieck einzeln (hw_begin_draw +
 * hw_triangles). Solange der Eingangszustand byte-gleich bleibt (memcmp
 * gegen g_state_in, dieselbe Texturgeneration, keine Invalidierung
 * dazwischen), werden die Dreiecke nur gesammelt und spaeter mit EINEM
 * Draw aus einem dynamischen Vertexpuffer gezeichnet. D3D11 haelt die
 * Reihenfolge der Primitive innerhalb eines Draws ein (Tiefe, Stencil,
 * Blending), das Ergebnis ist dasselbe wie mit Einzel-Draws.
 * LogicOp/Shader-Blending lesen eine Momentaufnahme des Ziels (g_color_shadow)
 * vor dem Draw. Die Momentaufnahme entsteht deshalb direkt vor jedem
 * Batch-Draw, und ein Batch nimmt nur Dreiecke auf, deren Pixel sich nicht
 * mit einem frueheren Dreieck desselben Batches ueberschneiden (Abdeckung
 * je Pixel in g_cov nach den D3D11-Rasterregeln: 16.8-Festkomma,
 * Pixelmitte, Top-Left-Regel). So liest jedes Fragment genau den
 * Zielwert, den Einzel-Draws (und der Software-Pfad) sehen wuerden.
 * Schichten (Arbeitspaket 12): ein Dreieck bekommt die Schicht
 * 1 + (hoechste Schicht der Pixel, die es abdeckt); jedes Pixel merkt sich
 * die Schicht seines letzten Dreiecks (g_lay). pend_flush zeichnet Schicht
 * fuer Schicht, je Schicht mit eigener Momentaufnahme ihres Rechtecks.
 * Innerhalb einer Schicht teilen Dreiecke keine Pixel; deckt ein spaeteres
 * Dreieck ein Pixel eines frueheren ab, liegt es in einer hoeheren Schicht.
 * Je Pixel bleibt die Reihenfolge der Dreiecke also erhalten (Farbe, Tiefe,
 * Stencil), und jedes Fragment liest den Stand nach allen frueheren
 * Dreiecken an diesem Pixel - dasselbe Ergebnis wie Einzel-Draws, mit so
 * vielen Momentaufnahmen, wie Schichten noetig sind (bisher: Batch zeichnen
 * bei jeder Ueberschneidung). */
#define HW_PEND_CAP 6144                 /* Vertices im CPU-Puffer */
#define HW_VB_CAP   (HW_PEND_CAP * 16)   /* Vertices im D3D-Ringpuffer */
static ID3D11Buffer *g_vb;
static UINT g_vb_pos;
static HwVertex g_pend[HW_PEND_CAP];
static int g_pend_n;
static HwDrawState g_state_in;           /* Eingangszustand des Batches */
static int g_batch_ok;                   /* g_state_in gilt fuer den Fast-Path */
static unsigned long long g_batches;     /* tatsaechliche D3D-Draws */
#define HW_SUBMIT_BATCHES 32             /* D3D-Draws je vorzeitiger Uebergabe */
static unsigned g_submit_cnt;
static unsigned long long g_submits;     /* vorzeitige Uebergaben (Flush) */
static int g_cov_track;                  /* Batch braucht Momentaufnahme */
static unsigned g_begin_serial;          /* volle hw_begin_draw-Aufrufe */
static uint16_t *g_cov;                  /* Batch-Id je Pixel */
static int g_cov_w, g_cov_h;
static uint16_t g_cov_id = 1;
static uint16_t *g_lay;                  /* Schicht je Pixel (gilt, wenn g_cov == g_cov_id) */
#define HW_LAY_CAP (HW_PEND_CAP / 3)
static uint16_t g_tri_lay[HW_LAY_CAP];   /* Schicht je wartendem Dreieck (ab 1) */
static int g_lay_n;                      /* hoechste Schicht im Batch (0 = keine) */
static int g_lay_x0[HW_LAY_CAP + 1], g_lay_y0[HW_LAY_CAP + 1];   /* Rechteck je Schicht */
static int g_lay_x1[HW_LAY_CAP + 1], g_lay_y1[HW_LAY_CAP + 1];
/* Dasselbe fuer den Durchgang in interner Aufloesung (x0, y0, x1, y1): alle
 * nativen Pixel, die ein Dreieck beruehrt, nicht nur die mit abgedeckter
 * Mitte. Dessen feinere Pixel reichen ueber das native Rechteck hinaus und
 * laesen sonst einen alten Untergrund (Striche an Symbolkanten). */
static int g_lay_hr[HW_LAY_CAP + 1][4];
static int g_lay_cnt[HW_LAY_CAP + 2];    /* Zaehlsortierung beim Zeichnen */
static HwVertex g_pend_sorted[HW_PEND_CAP];
static ID3D11RasterizerState *g_rs;
static ID3D11DepthStencilState *g_dss;
static ID3D11BlendState *g_bs;

static ID3D11Texture2D *g_color_tex;
static ID3D11RenderTargetView *g_color_rtv;
static ID3D11Texture2D *g_color_stage;
static ID3D11Texture2D *g_color_shadow;
static ID3D11ShaderResourceView *g_color_shadow_srv;
static ID3D11Texture2D *g_depth_dsv_tex;
static ID3D11DepthStencilView *g_dsv;
static ID3D11Texture2D *g_depth_stage;

static int g_ready;
static int g_warp;
static int g_target_w, g_target_h;
static HwDrawState g_state;
static int g_have_state;
static int g_guest_dirty = 1;
static int g_rendered;          /* GPU-Ergebnisse stehen noch nicht im Gast */
static int g_depth_dirty;       /* seit dem letzten Flush wurde Tiefe/Stencil geschrieben */
/* Arbeitspaket 10: Id des noch nicht zurueckgelesenen Ergebnisses (HwPub) je
 * Teil des aktuellen Ziels (0 Farbe, 1 Tiefe/Stencil); 0 = keins. Solange es
 * lebt, sind die Gastseiten geschuetzt und damit unveraendert. */
static unsigned long long g_pend_id[2];
/* Arbeitspaket 10: Pixelzeilen (D3D-Orientierung) des aktuellen Ziels, die
 * Dreiecke seit dem Laden bzw. der letzten Veroeffentlichung beruehrt haben
 * koennen (konservativ). Ausserhalb stimmen GPU-Inhalt und Gastbytes
 * ueberein; ein Leser dort braucht kein Ruecklesen. */
static int g_dirty_y0 = 0x7FFFFFFF, g_dirty_y1 = -1;
static unsigned long long g_draws, g_flushes;
static unsigned long long g_depth_writes;
static unsigned long long g_tex_uploads;
static uint32_t g_dss_key = 0xFFFFFFFFu;
static uint32_t g_bs_key = 0xFFFFFFFFu;

/* Schattenkopie des zuletzt synchronisierten Gast-Ziels. hw_list_begin()
 * vergleicht sie mit dem Gastpuffer: nur wenn die CPU zwischen zwei
 * Kommandolisten hineingeschrieben hat, wird das D3D-Ziel verworfen und neu
 * geladen. Kosten je Liste: ein memcmp ueber Farb- und Tiefenziel (bei
 * 400x240 RGBA8+D24 rund 0,67 MB); ein Neuladen kostet nur bei echter
 * Gast-Aenderung. */
static unsigned char *g_sh_color, *g_sh_depth;
static uint32_t g_sh_color_cap, g_sh_depth_cap;
static uint32_t g_sh_color_len, g_sh_depth_len;
static int g_sh_valid;
static unsigned long long g_sync_kept, g_sync_reloads;
static unsigned long long g_target_loads;   /* volle Gast->D3D-Ladungen */
static unsigned long long g_tgt_clears;     /* Diagnose: Teile per Clear geladen */

/* ---- Texturcache -------------------------------------------------------
 * Schluessel: Guest-Offset, Format, Breite/Hoehe und Bytezahl (die
 * PICA-Texturgroesse 0x82 bestimmt Dimensionen und damit die Mip-Stufen; der
 * Port dekodiert wie der Software-Pfad nur Level 0). Der Cache haelt mehrere
 * Texturen gleichzeitig (der Titel wechselt je Draw zwischen vielen), damit
 * ein erneutes Binden ohne Dekodieren/Upload auskommt. Der Inhalt wird per
 * FNV-1a ueber die Quellbytes geprueft:
 *   (a) GX-Schreiboperationen (MemoryFill/DisplayTransfer/TextureCopy/
 *       RequestDma/Y2R) markieren nur die ueberlappenden Eintraege als stale,
 *   (b) HW-Rueckschreiben/SW-Draws erhoehen die Texturgeneration; jeder
 *       Eintrag merkt sich die zuletzt gepruefte Generation (gen_seen).
 *       Eine globale "schon gesehen"-Marke reicht nicht: ein Draw, der nur
 *       Textur B bindet, wuerde die neue Generation fuer A mitverbrauchen,
 *   (c) CPU-Schreibzugriffe erkennt der Hash einmal pro Kommandoliste je
 *       Textur (hw_list_begin erhoeht g_list_serial). */
typedef struct {
    uint32_t offset, bytes, fmt, w, h;
    uint64_t hash;
    uint32_t list_seen;         /* Kommandolisten-Serie der letzten Pruefung */
    uint32_t gen_seen;          /* Texturgeneration der letzten Pruefung */
    uint32_t last_use;          /* LRU */
    int stale;                  /* Schreibzugriff im Bereich -> neu pruefen */
    int valid;                  /* hash passt zum hochgeladenen Bild */
    unsigned char *src;         /* Quellbytes des hochgeladenen Bildes */
    uint32_t src_len;           /* (Kachelbereich, fuer Teil-Uploads) */
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    /* Folgeschritt Arbeitspaket 10 (tex_overlay): Kachelzeilen, die ein noch
     * nicht zurueckgelesenes Ziel ueberlappen, stammen aus dessen GPU-Kopie
     * (HwPub ov_id im Stand ov_ver); hash/src beschreiben dort die (wegen des
     * Seitenschutzes unveraenderten) alten Gastbytes. force_full: der naechste
     * Upload dekodiert alles neu (Ergebnis verworfen, Gastbytes ungleich).
     * ov_id2/ov_ver2 (Arbeitspaket 13): zweite Quelle, ein verzoegerter
     * DisplayTransfer (Fenster B in tex_overlay). */
    unsigned long long ov_id, ov_ver, ov_id2, ov_ver2;
    int force_full;
    uint64_t up_hash;           /* Texturfilter NET: Inhalt der letzten Anfrage */
    uint32_t up_list;           /* ... und seit wann er unveraendert ist */
} HwTexSlot;

/* Muss alle Texturen eines Bildes fassen, sonst dekodiert jedes Bild alles
 * neu: eine 3D-Stadt (Fantasy Life) bindet weit ueber hundert. */
#define HW_TEX_CACHE_N 512
#define HW_TEX_CACHE_BYTES (384ull * 1024ull * 1024ull)

static HwTexSlot g_texcache[HW_TEX_CACHE_N];
/* Kurzschluessel gueltiger Eintraege (0 = frei), dicht gepackt: gesucht wird
 * je Draw und Einheit. */
static uint32_t g_texkey[HW_TEX_CACHE_N];
static uint32_t tex_key(uint32_t offset, uint32_t fmt, uint32_t w, uint32_t h, uint32_t bytes)
{
    uint32_t k = (offset >> 3) * 2654435761u ^ fmt * 0x9E3779B1u ^ (w << 16 | h) ^ bytes * 31u;
    return k ? k : 1u;
}
static ID3D11ShaderResourceView *g_up_srv[3];  /* vierfaches Bild je Einheit (NET) */
static int g_texbind[3] = { -1, -1, -1 };   /* Cache-Index je Einheit */
static unsigned long long g_tex_cache_bytes;
static uint32_t g_tex_clock;                /* LRU-Zeitstempel */
static ID3D11ShaderResourceView *g_tex_dummy;
static uint32_t g_list_serial;      /* hw_list_begin() */
static unsigned long long g_tex_upload_us;
static unsigned long long g_tex_partial;      /* Teil-Uploads (Diagnose) */
static unsigned long long g_tex_upload_key, g_tex_upload_hash;  /* Diagnose */
static int g_tex_diag = -1;         /* HLE_GTIME/HLE_HW_STATE (nur Diagnose) */

/* ---- M17: interne Aufloesung und Anzeige auf der GPU --------------------
 *
 * Gastsichtbar bleibt alles wie bisher: gerendert wird weiter in das native
 * Ziel (g_color_tex, Gastgroesse), und hw_flush_to_guest schreibt dessen
 * Inhalt ins Gast-VRAM. Zusaetzlich gehoert zu jedem Ziel eine
 * "Oberflaeche" (HwSurf) in interner Aufloesung (Faktor g_scale): bei
 * g_scale > 1 zeichnet pend_flush jeden Batch ein zweites Mal hinein
 * (Viewport/Scissor/Tiefe skaliert), bei g_scale == 1 ist sie eine
 * GPU-Kopie des nativen Ziels nach dem Rueckschreiben. Die Oberflaeche wird
 * nie zurueckgelesen; sie dient nur der Anzeige.
 *
 * Gueltigkeit: Jede Oberflaeche merkt sich einen Hash der Gastbytes von
 * Farb- und Tiefenpuffer zu dem Zeitpunkt, an dem GPU-Inhalt und Gast
 * uebereinstimmten (nach dem Laden bzw. Rueckschreiben). Beim naechsten
 * Laden desselben Ziels wird nur bei gleichem Hash weitergerendert, sonst
 * (CPU-/MemoryFill-/Transfer-/Software-Schreibzugriff) wird der neue
 * Gastinhalt auf die interne Aufloesung vergroessert.
 *
 * DisplayTransfer (hw_display_transfer): Liegt die Quelle als gueltige
 * Oberflaeche vor (Hash der Quellbytes passt), rechnet die GPU denselben
 * Transfer (Flip, 2x1/2x2-Mittelung, Formatquantisierung) in interner
 * Aufloesung in eine Anzeigeflaeche (HwDisp) zum Ziel-Framebuffer. Der
 * CPU-Transfer in den Gastspeicher laeuft unveraendert. Die Anzeige
 * (runtime/gpu/hw_present.c) nimmt die Anzeigeflaeche nur, wenn der Hash
 * der aktuellen Framebuffer-Bytes noch dem Stand nach dem Transfer
 * entspricht; sonst zeigt sie das CPU-Bild aus dem Gastspeicher.
 *
 * Sperre: Das Immediate-Context gehoert dem GX-Worker; die Anzeige laeuft im
 * Fenster-Thread. Alle oeffentlichen Einstiege, die den Context benutzen,
 * nehmen g_hw_cs (hw_lock). */
static CRITICAL_SECTION g_hw_cs;
static volatile LONG g_hw_cs_init;
/* Diagnose (HLE_HW_STATE): Wartezeit auf die Sperre, nur wenn sie belegt war. */
static volatile LONG64 g_lock_wait_us;
static unsigned long long hw_now_us(void);
static void hw_lock_enter(void)
{
    if (!g_hw_cs_init) return;
    if (!TryEnterCriticalSection(&g_hw_cs)) {
        unsigned long long t0 = hw_now_us();
        EnterCriticalSection(&g_hw_cs);
        InterlockedExchangeAdd64(&g_lock_wait_us, (LONG64)(hw_now_us() - t0));
    }
}
static void hw_lock_leave(void) { if (g_hw_cs_init) LeaveCriticalSection(&g_hw_cs); }

static int g_scale = 1;

/* Texturfilter der internen Aufloesung: zweite Variante des Pixelshaders
 * (Makro HW_TEXFILTER) plus Geometry-Shader fuer das Texelrechteck je
 * Dreieck; wird beim ersten internen Durchgang uebersetzt und nur dort
 * gebunden. g_filt_state: 0 noch nicht versucht, 1 bereit, -1 fehlgeschlagen. */
static int g_texfilter = HW_TEXFILTER_NONE;     /* Schrift und Menues */
static int g_texfilter3 = HW_TEXFILTER_NONE;    /* 3D-Welt */
/* Ohne Filter, aber mit Texturpaket: PACK nimmt die Bilder des Pakets und
 * laesst alles andere wie nativ. */
#define TF_PACK 6
#define TF_SET(ST) ((ST)->world ? g_texfilter3 : g_texfilter)
#define TF_MODE(ST) (TF_SET(ST) == HW_TEXFILTER_NONE && texpack_on() ? TF_PACK : TF_SET(ST))
#define TF_REDRAW(M) ((M) == HW_TEXFILTER_NET || (M) == HW_TEXFILTER_SOFT)
static int g_filt_state;
static int g_filt_cb_mode = -1;
static ID3D11PixelShader *g_ps_filt;
static ID3D11GeometryShader *g_gs_filt;
static ID3D11Buffer *g_filt_cb;
/* Texturfilter NET: Bitmaske der Einheiten mit vierfachem Bild, Sampler */
static ID3D11Buffer *g_up_cb[8];
static ID3D11SamplerState *g_up_smp;

typedef struct {
    int valid;
    unsigned char *color_mem, *depth_mem;
    uint32_t color_fmt, depth_fmt;
    int w, h;                                   /* native Groesse */
    ID3D11Texture2D *ctex;                      /* w*s x h*s RGBA8 */
    ID3D11RenderTargetView *crtv;
    ID3D11ShaderResourceView *csrv;
    ID3D11Texture2D *dtex;                      /* nur s > 1 */
    ID3D11DepthStencilView *dsv;
    uint64_t chash, dhash;
    uint32_t clen, dlen;
    int cvalid, dvalid;
    /* Nur Ziele, die schon einmal Quelle eines DisplayTransfers waren,
     * werden in interner Aufloesung mitgerendert (shown). Zwischenziele
     * (Render-to-Texture, z. B. die 3D-Figuren im Dialog) sampelt der
     * Renderer ohnehin nativ; der zweite Durchgang waere dort nur Last.
     * hr_skipped: seit dem Laden ohne zweiten Durchgang gezeichnet ->
     * interne Kopie veraltet. */
    int shown, hr_skipped;
    unsigned long long last_use;
    /* Zwischenbilder: gleiche Groesse wie ctex/dtex; mid_n = angelegt und
     * auf demselben Stand mitgefuehrt. */
    ID3D11Texture2D *mctex[HW_INTERP_MAX], *mdtex[HW_INTERP_MAX];
    ID3D11RenderTargetView *mrtv[HW_INTERP_MAX];
    ID3D11ShaderResourceView *msrv[HW_INTERP_MAX];
    ID3D11DepthStencilView *mdsv[HW_INTERP_MAX];
    int mid_n;
    /* Arbeitspaket 10: chash/dhash werden erst gebildet, wenn das
     * veroeffentlichte Ergebnis (HwPub-Id) im Gast steht. */
    unsigned long long cpend, dpend;
    /* Kantenglaettung: Raeumliches gezeichnet und noch nicht geglaettet,
     * betroffenes Rechteck (native Pixel, x1/y1 ausschliesslich). */
    int aa_3d, aa_x0, aa_y0, aa_x1, aa_y1;
} HwSurf;
#define HW_SURF_N 8
static HwSurf g_surf[HW_SURF_N];
static HwSurf *g_cur_surf;
static unsigned long long g_surf_clock;
/* Momentaufnahme fuer Shader-Blending in interner Aufloesung */
static ID3D11Texture2D *g_hr_shadow;
static ID3D11ShaderResourceView *g_hr_shadow_srv;
static int g_hr_shadow_w, g_hr_shadow_h;
/* Natives Ziel als SRV (nur s > 1: Vergroessern nach dem Laden) */
static ID3D11ShaderResourceView *g_color_srv, *g_depth_srv, *g_stencil_srv;
/* Native Bindungen des laufenden Draws (pend_flush wechselt bei s > 1) */
static D3D11_VIEWPORT g_vp_nat;
static D3D11_RECT g_rc_nat;
static int g_shadow_on;

typedef struct {
    int valid;
    const unsigned char *dst;                   /* Gast-Framebuffer */
    uint32_t len, fmt, ow, oh;                  /* Bytes, Format, Zeilenlaenge/Zeilen */
    ID3D11Texture2D *tex;                       /* ow*s x oh*s, Gast-Orientierung */
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
    int tw, th;
    uint64_t hash;
    unsigned long long last_use;
    /* Zwischenbilder zu diesem Bild */
    ID3D11Texture2D *mtex[HW_INTERP_MAX];
    ID3D11RenderTargetView *mrtv[HW_INTERP_MAX];
    ID3D11ShaderResourceView *msrv[HW_INTERP_MAX];
    int mid_n;
    /* Folgeschritt Arbeitspaket 10: Id des verzoegerten DisplayTransfers
     * (HwPub), solange er lebt, gilt die Flaeche ohne Hash (die Gastbytes
     * entstehen erst beim Zugriff); danach bildet pub_post den Hash. */
    unsigned long long pub;
} HwDisp;
#define HW_DISP_N 6
static HwDisp g_disp[HW_DISP_N];
static unsigned long long g_disp_gpu, g_disp_cpu;   /* Diagnose: GPU-Transfers / ohne Oberflaeche */

/* Hilfspipeline (Vergroessern, Transfer) */
static ID3D11VertexShader *g_fs_vs;
static ID3D11PixelShader *g_up_ps, *g_upd_ps, *g_ups_ps, *g_dt_ps;
static ID3D11Buffer *g_util_cb;
static ID3D11DepthStencilState *g_dss_upd, *g_dss_ups[8];
static ID3D11BlendState *g_bs_util;
static ID3D11RasterizerState *g_rs_util;

static uint64_t fnv1a(const unsigned char *p, uint32_t n);
static void surf_attach(const HwDrawState *st);
static void surf_after_publish(unsigned long long cid, unsigned long long did);
/* Arbeitspaket 10: Ruecklesen bei Bedarf (siehe "Veroeffentlichen"). */
static int pub_live(unsigned long long id);
static void pub_access_l(const unsigned char *p, uint64_t len, int mode, const char *why);
static void pub_resolve_all_l(const char *why);
static int hw_publish_l(void);
static void pub_release_all(void);
static int g_pub_used;               /* lebende HwPub-Eintraege */
static int tex_pub_probe(const HwDrawState *st, const HwTexture *t, unsigned long long *id,
                         unsigned long long *ver, unsigned long long *id2,
                         unsigned long long *ver2);
static int tex_overlay(HwTexSlot *s, const HwDrawState *st, const HwTexture *t,
                       unsigned long long id, unsigned long long id2);
static ID3D11PixelShader *g_ov_ps;   /* OvPS (tex_overlay) */
static ID3D11Buffer *g_ov_cb;        /* OvCB (b1): Fenster B, Arbeitspaket 13 */
static void pool_release_all(void);
static void ov_release(void);
static unsigned long long pub_transfer_at(const unsigned char *dst);
/* Gastspeicher (Hauptansicht) und Zweitansicht (hw_set_guest_alias). */
static unsigned char *g_gm_base, *g_gm_alias;
static size_t g_gm_size;
/* Eigene Zugriffe des Renderers (Laden, Hashes, Schattenkopien) lesen ueber
 * die Zweitansicht: geschuetzte Seiten, die ein Ziel mit einem Nachbarpuffer
 * teilt, loesen so keinen Fehler aus. Vorher muss pub_access_l den Bereich
 * gemeldet haben (sonst stuende dort noch der alte Stand). */
static unsigned char *gv(const unsigned char *p)
{
    if (g_gm_alias != NULL && p >= g_gm_base && p < g_gm_base + g_gm_size)
        return g_gm_alias + (p - g_gm_base);
    return (unsigned char *)p;
}
static int tex_alpha_is_opacity(const HwDrawState *st, int u);
static void surf_release_all(void);
static void hr_bind(int hires);
static int hr_active(void);
static int util_init(void);
static void util_release(void);
static void filt_release(void);
static void spec_release(void);
static void pend_flush(void);
/* Diagnose (HLE_GTIME): Wandzeit je Abschnitt des HW-Pfads. */
static unsigned long long g_dg_flush_us, g_dg_wait_us, g_dg_begin_us, g_dg_tri_us;
static unsigned long long g_dg_hash_us, g_dg_lists, g_dg_ovl, g_dg_trk;
static unsigned long long g_dg_load_us, g_dg_loads;   /* create_targets */

static unsigned long long hw_now_us(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (unsigned long long)((double)now.QuadPart * 1000000.0 /
                                (double)freq.QuadPart);
}

static int tex_diag_on(void)
{
    if (g_tex_diag < 0) {
        const char *a = getenv("HLE_GTIME"), *b = getenv("HLE_HW_STATE");
        g_tex_diag = ((a && *a) || (b && *b)) ? 1 : 0;
    }
    return g_tex_diag;
}

const char *hw_driver_name(void) { return vkd_active() ? "vulkan" : g_warp ? "warp" : "hardware"; }
void hw_stats(unsigned long long *draws, unsigned long long *flushes) {
    if (draws) *draws = g_draws;
    if (flushes) *flushes = g_flushes;
}
void hw_target_sync_stats(unsigned long long *kept, unsigned long long *reloads) {
    if (kept) *kept = g_sync_kept;
    if (reloads) *reloads = g_sync_reloads;
}
unsigned long long hw_texture_uploads(void) { return g_tex_uploads; }
void hw_texture_stats(unsigned long long *uploads, unsigned long long *decode_us) {
    if (uploads) *uploads = g_tex_uploads;
    if (decode_us) *decode_us = g_tex_upload_us;
}
unsigned long long hw_depth_writes(void) { return g_depth_writes; }
unsigned long long hw_texture_partial_uploads(void) { return g_tex_partial; }
void hw_submit_stats(unsigned long long *batches, unsigned long long *submits) {
    if (batches) *batches = g_batches;
    if (submits) *submits = g_submits;
}
unsigned long long hw_target_loads(void) { return g_target_loads; }
int hw_available(void) { return g_ready; }
static void hw_invalidate_guest_l(void) {
    g_guest_dirty = 1; g_rendered = 0; g_pend_n = 0; g_batch_ok = 0;
}
static void hw_invalidate_textures_l(void)
{
    int i;
    g_batch_ok = 0;
    for (i = 0; i < HW_TEX_CACHE_N; i++) g_texcache[i].stale = 1;
}
/* Nur Slots, deren Quellbytes den Bereich ueberlappen, muessen neu geprueft
 * werden (GX-Schreiboperationen). Offset/bytes beziehen sich wie
 * HwTexture.offset auf den Gastpuffer. */
static void hw_invalidate_texture_range_l(uint32_t offset, uint32_t bytes)
{
    int i;
    if (bytes == 0u) return;
    g_batch_ok = 0;
    for (i = 0; i < HW_TEX_CACHE_N; i++) {
        HwTexSlot *s = &g_texcache[i];
        if (!s->valid) continue;
        if ((uint64_t)offset < (uint64_t)s->offset + s->bytes &&
            (uint64_t)s->offset < (uint64_t)offset + bytes)
            s->stale = 1;
    }
}
/* Ziel veroeffentlichen und den HW-Zielzustand verwerfen (der naechste
 * HW-Draw laedt neu aus dem Gast bzw. dem Zielcache). */
static void hw_release_target_l(void)
{
    if (g_have_state && g_rendered && !g_guest_dirty) hw_publish_l();
    g_pend_n = 0;
    g_batch_ok = 0;
    g_have_state = 0;
    g_rendered = 0;
    g_guest_dirty = 0;
}
static void hw_sync_guest_l(void)
{
    if (g_have_state && g_rendered && !g_guest_dirty) hw_publish_l();
    /* Software-Pfad: liest/schreibt Ziele und Texturen direkt im Gast. */
    pub_resolve_all_l("sw_pfad");
    /* Zielzustand verwerfen: der naechste HW-Draw laedt neu aus dem Gast. */
    g_pend_n = 0;
    g_batch_ok = 0;
    g_have_state = 0;
    g_rendered = 0;
    g_guest_dirty = 0;
}

/* ---- HLSL --------------------------------------------------------------
 * pica_cmp/PSOut wie im Grundgeruest; Textur- und TEV-Semantik folgt
 * runtime/gpu/gpu.c (p_wrap_coord, p_sample_tex, p_tev). */
static const char *k_hlsl =
    "cbuffer PicaCB : register(b0) {\n"
    "  float4 k_const;\n"
    "  float4 k_param;\n"
    "  float4 k_param2;\n"
    "  uint4  k_src[6];\n"
    "  uint4  k_mod[6];\n"
    "  uint4  k_ops[6];\n"
    "  uint4  k_cst[6];\n"
    "  uint4  k_scl[6];\n"
    "  uint4  k_buf;\n"
    "  uint4  k_tex0[3];\n"
    "  uint4  k_tex1[3];\n"
    "  uint4  k_tex2[3];\n"
    "  uint4  k_uint;\n"
    "  uint4  k_om;\n"
    "  uint4  k_blend;\n"
    "  uint4  k_fog;\n"
    "  uint4  k_fog_lut[128];\n"
    "};\n"
    "cbuffer LightCB : register(b1) {\n"
    "  uint4  l_cfg;\n"
    "  float4 l_gal;\n"
    "  uint4  l_in;\n"
    "  float4 l_scl[2];\n"
    "  float4 l_pos[8];\n"
    "  float4 l_spot[8];\n"
    "  float4 l_spec0[8];\n"
    "  float4 l_spec1[8];\n"
    "  float4 l_diff[8];\n"
    "  float4 l_amb[8];\n"
    "  float4 l_dist[8];\n"
    "  uint4  l_flag[8];\n"
    "};\n"
    /* Zugeschnittene Variante (spec_get): dieselben Namen wie oben, aber was
       den Rechenweg bestimmt, steht als Konstante da (SP_*); der Uebersetzer
       laesst alles andere weg. Zahlenwerte bleiben im Constant Buffer. */
    "#ifdef HW_SPEC\n"
    "static const uint4 z_src[6] = { SP_SRC };\n"
    "static const uint4 z_mod[6] = { SP_MOD };\n"
    "static const uint4 z_ops[6] = { SP_OPS };\n"
    "static const uint4 z_scl[6] = { SP_SCL };\n"
    "static uint4 z_buf = uint4(SP_BUF, k_buf.y, 0u, 0u);\n"
    "static uint4 z_tex0[3] = { uint4(k_tex0[0].xy, SP_W0), uint4(k_tex0[1].xy, SP_W1), uint4(k_tex0[2].xy, SP_W2) };\n"
    "static uint4 z_tex1[3] = { uint4(k_tex1[0].x, SP_T0), uint4(k_tex1[1].x, SP_T1), uint4(k_tex1[2].x, SP_T2) };\n"
    "static const uint4 z_tex2[3] = { uint4(SP_B0, 0u), uint4(SP_B1, 0u), uint4(SP_B2, 0u) };\n"
    "static float4 z_param = float4(k_param.xyz, SP_AT);\n"
    "static float4 z_param2 = float4(SP_AF, k_param2.y, k_param2.z, 0.0);\n"
    "static uint4 z_om = uint4(SP_OM, k_om.z, 0u);\n"
    "static const uint4 z_blend = uint4(SP_BLEND);\n"
    "static uint4 z_fog = uint4(SP_FOG, k_fog.z, 0u);\n"
    "static const uint4 z_lcfg = uint4(SP_LCFG);\n"
    "static const uint4 z_lin = uint4(SP_LIN, 0u, 0u);\n"
    "static const uint2 z_lfl[8] = { SP_LFL };\n"
    "#define k_src z_src\n"
    "#define k_mod z_mod\n"
    "#define k_ops z_ops\n"
    "#define k_scl z_scl\n"
    "#define k_buf z_buf\n"
    "#define k_tex0 z_tex0\n"
    "#define k_tex1 z_tex1\n"
    "#define k_tex2 z_tex2\n"
    "#define k_param z_param\n"
    "#define k_param2 z_param2\n"
    "#define k_om z_om\n"
    "#define k_blend z_blend\n"
    "#define k_fog z_fog\n"
    "#define l_cfg z_lcfg\n"
    "#define l_in z_lin\n"
    "#define L_CFG(I) z_lfl[I].x\n"
    "#define L_EN(I) z_lfl[I].y\n"
    "#define SP_LOOP [unroll]\n"
    "#else\n"
    "#define L_CFG(I) l_flag[I].x\n"
    "#define L_EN(I) l_flag[I].z\n"
    "#define SP_LOOP [loop]\n"
    "#endif\n"
    "Texture2D tex0 : register(t0);\n"
    "Texture2D tex1 : register(t1);\n"
    "Texture2D tex2 : register(t2);\n"
    "Texture2D tshadow : register(t3);\n"
    "Buffer<float2> g_lut : register(t4);\n"
    "struct VSIn { float4 pos : POSITION; float4 col : COLOR0;\n"
    "              float2 uv0 : TEXCOORD0; float2 uv1 : TEXCOORD1; float2 uv2 : TEXCOORD2;\n"
    "              float4 quat : TEXCOORD3; float4 vt : TEXCOORD4; };\n"
    "struct VSOut { float4 pos : SV_Position; float4 col : COLOR0;\n"
    "               float2 uv0 : TEXCOORD0; float2 uv1 : TEXCOORD1; float2 uv2 : TEXCOORD2;\n"
    "               float4 quat : TEXCOORD3; float4 vt : TEXCOORD4; };\n"
    /* HW_FIXZ (nur interner Durchgang mit zugeschnittenem Shader): die
       PICA-Tiefe entsteht schon an den Ecken und nicht je Pixel (SV_Depth),
       so verwirft die Grafikkarte Verdecktes vor dem Pixelshader. */
    "#ifdef HW_FIXZ\n"
    "struct PSOut { float4 col : SV_Target0; };\n"
    "cbuffer FixzCB : register(b5) { float4 k_fixz; };\n"
    "#else\n"
    "struct PSOut { float4 col : SV_Target0; float4 dep : SV_Target1; float d : SV_Depth; };\n"
    "#endif\n"
    "VSOut VSMain(VSIn i) {\n"
    "  VSOut o;\n"
    "  o.pos = float4(i.pos.x, -i.pos.y, -i.pos.z, i.pos.w);\n"
    "#ifdef HW_FIXZ\n"
    "  o.pos.z = i.pos.z * k_fixz.x + i.pos.w * k_fixz.y;\n"
    "#endif\n"
    "  o.col = i.col;\n"
    "  o.uv0 = i.uv0; o.uv1 = i.uv1; o.uv2 = i.uv2;\n"
    "  o.quat = i.quat; o.vt = i.vt;\n"
    "  return o;\n"
    "}\n"
    "#ifdef HW_MIDVS\n"
    "struct VSInMid { float4 pos : POSITION; float4 col : COLOR0;\n"
    "              float2 uv0 : TEXCOORD0; float2 uv1 : TEXCOORD1; float2 uv2 : TEXCOORD2;\n"
    "              float4 quat : TEXCOORD3; float4 vt : TEXCOORD4;\n"
    "              float4 prev : TEXCOORD5; float4 puv : TEXCOORD6; };\n"
    "cbuffer MidCB : register(b3) { float4 k_mid; };\n"
    /* pos + (prev - pos) * Rest: Unbewegtes ergibt exakt pos. */
    "VSOut VSMid(VSInMid i) {\n"
    "  VSIn a;\n"
    "  a.pos = i.prev.w < -1e29 ? float4(0, 0, 0, -1) : i.pos + (i.prev - i.pos) * k_mid.x;\n"
    "  a.col = i.col; a.uv2 = i.uv2; a.quat = i.quat; a.vt = i.vt;\n"
    "  a.uv0 = i.uv0 + (i.puv.xy - i.uv0) * k_mid.x;\n"
    "  a.uv1 = i.uv1 + (i.puv.zw - i.uv1) * k_mid.x;\n"
    "  return VSMain(a);\n"
    "}\n"
    "#endif\n"
    "bool pica_cmp(uint fn, uint a, uint b) {\n"
    "  if (fn == 0) return false;\n"
    "  if (fn == 1) return true;\n"
    "  if (fn == 2) return a == b;\n"
    "  if (fn == 3) return a != b;\n"
    "  if (fn == 4) return a < b;\n"
    "  if (fn == 5) return a <= b;\n"
    "  if (fn == 6) return a > b;\n"
    "  return a >= b;\n"
    "}\n"
    "int wrap_coord(uint mode, int v, int size) {\n"
    "  if (mode == 4) {\n"
    "    if (v < 0) v = (int)((uint)v % (uint)size);\n"
    "    if (v < 0) v = 0;\n"
    "    if (v > size - 1) v = size - 1;\n"
    "    return v;\n"
    "  }\n"
    "  if (mode == 0) {\n"
    "    if (v < 0) v = 0;\n"
    "    if (v > size - 1) v = size - 1;\n"
    "    return v;\n"
    "  }\n"
    "  if (mode == 1) return v;\n"
    "  if (mode == 3) {\n"
    "    uint c = (uint)v % (uint)(2 * size);\n"
    "    if (c >= (uint)size) c = (uint)(2 * size) - 1u - c;\n"
    "    return (int)c;\n"
    "  }\n"
    "  return (int)((uint)v % (uint)size);\n"
    "}\n"
    "uint4 fetch_tex(uint unit, int x, int y) {\n"
    "  float4 c;\n"
    "  int3 p = int3(x, y, 0);\n"
    "  if (unit == 0) c = tex0.Load(p);\n"
    "  else if (unit == 1) c = tex1.Load(p);\n"
    "  else c = tex2.Load(p);\n"
    "  return (uint4)round(c * 255.0);\n"
    "}\n"
    "uint4 sample_unit(uint unit, float2 uv) {\n"
    "  uint4 c0 = k_tex0[unit];\n"
    "  uint4 c1 = k_tex1[unit];\n"
    "  uint4 c2 = k_tex2[unit];\n"
    "  if (c1.y == 0 || c1.w == 5) return uint4(0, 0, 0, 0);\n"
    "  if (c2.x == 0) return uint4(0, 0, 0, 255);\n"
    "  int w = (int)c0.x, h = (int)c0.y;\n"
    "  if (w <= 0 || h <= 0) return uint4(0, 0, 0, 0);\n"
    "  uint border = c1.x;\n"
    "  uint ws = c0.z, wt = c0.w;\n"
    /* Texelwahl (Nearest, wie p_texel_index) auf einem Raster
       von 1/4096 Texel: Liegt eine Pixelmitte exakt auf einer Texelgrenze
       (2:1-Verkleinerung der 3D-Zwischenbilder im Dialog), liefert die
       D3D-Interpolation der Grafikkarte knapp k - eps und damit ueberall den
       Nachbartexel (M9-Bildvergleich: ganze 3D-Ebene um einen Texel
       versetzt, Mund-/Augenlinien fehlten; tests/hw_selftest.c Szene X2,
       WARP interpoliert dort exakt). Der Software-Pfad trifft k meist, an
       einzelnen Pixeln mit float32-Baryzentren auch k - ulp.
       Das Raster ist feiner als die PICA-Texturkoordinaten (f24, 16 Bit
       Mantisse; Azahar interpoliert Attribute in f24) und groeber als der
       D3D-Interpolationsfehler; 1/16384 war gemessen zu fein. */
    "  int s = (int)floor(round(uv.x * (float)w * 4096.0) / 4096.0);\n"
    "  int t = (int)floor(round(uv.y * (float)h * 4096.0) / 4096.0);\n"
    "  bool bs = (ws == 1) ? (s < 0 || s >= w) : (ws == 5 && s >= w);\n"
    "  bool bt = (wt == 1) ? (t < 0 || t >= h) : (wt == 5 && t >= h);\n"
    "  if (bs || bt)\n"
    "    return uint4(border & 0xFFu, (border >> 8) & 0xFFu,\n"
    "                 (border >> 16) & 0xFFu, (border >> 24) & 0xFFu);\n"
    "  s = wrap_coord(ws, s, w);\n"
    "  t = wrap_coord(wt, t, h);\n"
    "  if (s < 0 || s >= w || t < 0 || t >= h) return uint4(0, 0, 0, 0);\n"
    "  if (c1.z != 0) {\n"
    "    float fx = uv.x * (float)w - 0.5;\n"
    "    float fy = uv.y * (float)h - 0.5;\n"
    "    int x0 = (int)floor(fx), y0 = (int)floor(fy);\n"
    "    float ax = fx - floor(fx), ay = fy - floor(fy);\n"
    "    float4 acc = 0.0;\n"
    "    [unroll] for (int j = 0; j < 2; j++) {\n"
    "      [unroll] for (int i = 0; i < 2; i++) {\n"
    "        float wx = i ? ax : 1.0 - ax;\n"
    "        float wy = j ? ay : 1.0 - ay;\n"
    "        int sx = wrap_coord(ws, x0 + i, w);\n"
    "        int ty = wrap_coord(wt, y0 + j, h);\n"
    "        acc += (float4)fetch_tex(unit, sx, h - 1 - ty) * (wx * wy);\n"
    "      }\n"
    "    }\n"
    "    return (uint4)round(acc);\n"
    "  }\n"
    "  return fetch_tex(unit, s, h - 1 - t);\n"
    "}\n"
    /* Texturfilter fuer den Durchgang in interner Aufloesung (nur Anzeige,
       docs/FRONTEND.md "Texturfilter"). Alles zwischen #ifdef HW_TEXFILTER
       und #endif existiert nur in der zweiten Shader-Variante; ohne das
       Makro ergibt der Praeprozessor exakt den bisherigen Quelltext, der
       native Durchgang bleibt also bitgleich (gleicher Bytecode). */
    "#ifdef HW_TEXFILTER\n"
    "cbuffer FiltCB : register(b2) { uint4 f_cfg; };\n"
    "cbuffer UpCB : register(b4) { uint4 f_up; };\n"
    "#ifdef HW_SPEC\n"
    "static uint4 z_fcfg = uint4(SP_FILT, f_cfg.y, 0u, 0u);\n"
    "static const uint4 z_fup = uint4(SP_UP, 0u, 0u, 0u);\n"
    "#define f_cfg z_fcfg\n"
    "#define f_up z_fup\n"
    "#endif\n"
    "Texture2D up0 : register(t5);\n"
    "Texture2D up1 : register(t6);\n"
    "Texture2D up2 : register(t7);\n"
    "SamplerState smp_up : register(s0);\n"
    "struct PSIn { float4 pos : SV_Position; float4 col : COLOR0;\n"
    "              float2 uv0 : TEXCOORD0; float2 uv1 : TEXCOORD1; float2 uv2 : TEXCOORD2;\n"
    "              float4 quat : TEXCOORD3; float4 vt : TEXCOORD4;\n"
    "              nointerpolation int4 rc0 : TEXCOORD5; nointerpolation int4 rc1 : TEXCOORD6;\n"
    "              nointerpolation int4 rc2 : TEXCOORD7; nointerpolation uint rfl : TEXCOORD8; };\n"
    "float2 uv_of(VSOut v, uint u) { return (u == 0u) ? v.uv0 : ((u == 1u) ? v.uv1 : v.uv2); }\n"
    /* Je Dreieck und Einheit das gesampelte Texelrechteck (Atlas: Nachbar-
       Glyphen/-Sprites liegen ausserhalb). Ist das Dreieck im Texturraum
       ein rechtwinkliges mit achsparallelen Katheten (Haelfte eines
       Sprite-Quads: Flaeche = halbe Bounding-Box), klemmt der Filter seine
       Nachbartexel auf dieses Rechteck (rfl Bit 2u: s, Bit 2u+1: t);
       sonst (3D-Netze, Kacheln ueber die ganze Textur) gilt der Wrap-Modus. */
    "[maxvertexcount(3)]\n"
    "void GSMain(triangle VSOut v[3], inout TriangleStream<PSIn> os) {\n"
    "  int4 rc[3];\n"
    "  uint fl = 0u;\n"
    "  [unroll] for (uint u = 0u; u < 3u; u++) {\n"
    "    float2 sz = float2((float)k_tex0[u].x, (float)k_tex0[u].y);\n"
    "    float2 a = uv_of(v[0], u) * sz, b = uv_of(v[1], u) * sz, c = uv_of(v[2], u) * sz;\n"
    "    float2 mn = min(a, min(b, c)), mx = max(a, max(b, c));\n"
    "    float2 ex = mx - mn;\n"
    "    float ar = abs((b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y));\n"
    "    bool rect = ex.x > 0.0 && ex.y > 0.0 && abs(ar - ex.x * ex.y) <= 0.01 * ex.x * ex.y;\n"
    "    int2 lo = (int2)floor(mn + 1.0 / 256.0);\n"
    "    int2 hi = max((int2)ceil(mx - 1.0 / 256.0) - 1, lo);\n"
    "    rc[u] = int4(lo, hi);\n"
    "    if (rect && ex.x < sz.x) fl |= 1u << (2u * u);\n"
    "    if (rect && ex.y < sz.y) fl |= 2u << (2u * u);\n"
    "  }\n"
    "  [unroll] for (uint j = 0u; j < 3u; j++) {\n"
    "    PSIn o;\n"
    "    o.pos = v[j].pos; o.col = v[j].col;\n"
    "    o.uv0 = v[j].uv0; o.uv1 = v[j].uv1; o.uv2 = v[j].uv2;\n"
    "    o.quat = v[j].quat; o.vt = v[j].vt;\n"
    "    o.rc0 = rc[0]; o.rc1 = rc[1]; o.rc2 = rc[2]; o.rfl = fl;\n"
    "    os.Append(o);\n"
    "  }\n"
    "}\n"
    /* Texel (s, t) im PICA-Texturraum. Ist das Alpha der Textur Deckkraft
       (k_tex2[u].z, tex_alpha_is_opacity), wird vormultipliziert gemischt
       (ft_w): so mischen transparente Texel mit beliebigem RGB keinen
       Farbsaum ein; der winzige Zuschlag erhaelt die Farbe, wo alles
       transparent ist. Sonst sind Farbe und Alpha unabhaengig: Fantasy Life
       legt in das Alpha der Figuren, wo die Kleidung eingefaerbt wird.
       Gepackt als RGBA8 in einem uint: der xBRZ-Kern haelt 25 Texel, als
       float4 waeren das 100 Register fuer den ganzen Shader (gemessen:
       weniger Wellen je Recheneinheit, auch wo der Filter nicht greift). */
    "uint ft_texp(uint unit, int s, int t, int w, int h, int4 rc, uint fl) {\n"
    "  if ((fl & 1u) != 0u) s = clamp(s, rc.x, rc.z);\n"
    "  if ((fl & 2u) != 0u) t = clamp(t, rc.y, rc.w);\n"
    "  s = clamp(wrap_coord(k_tex0[unit].z, s, w), 0, w - 1);\n"
    "  t = clamp(wrap_coord(k_tex0[unit].w, t, h), 0, h - 1);\n"
    "  uint4 c = fetch_tex(unit, s, h - 1 - t);\n"
    "  return c.r | (c.g << 8) | (c.b << 16) | (c.a << 24);\n"
    "}\n"
    "static float ft_m = 1.0;\n"
    "float ft_w(float a) { return (ft_m != 0.0) ? a + 1.0 / 65536.0 : 1.0; }\n"
    "float4 ft_un(uint v) {\n"
    "  float4 c = float4(v & 255u, (v >> 8) & 255u, (v >> 16) & 255u, v >> 24) / 255.0;\n"
    "  return float4(c.rgb * ft_w(c.a), c.a);\n"
    "}\n"
    "float4 ft_linear(uint unit, float2 p, int w, int h, int4 rc, uint fl) {\n"
    "  float2 f = p - 0.5;\n"
    "  float2 f0 = floor(f);\n"
    "  int2 i0 = (int2)f0;\n"
    "  float2 a = f - f0;\n"
    "  float4 c00 = ft_un(ft_texp(unit, i0.x, i0.y, w, h, rc, fl));\n"
    "  float4 c10 = ft_un(ft_texp(unit, i0.x + 1, i0.y, w, h, rc, fl));\n"
    "  float4 c01 = ft_un(ft_texp(unit, i0.x, i0.y + 1, w, h, rc, fl));\n"
    "  float4 c11 = ft_un(ft_texp(unit, i0.x + 1, i0.y + 1, w, h, rc, fl));\n"
    "  return lerp(lerp(c00, c10, a.x), lerp(c01, c11, a.x), a.y);\n"
    "}\n"
    /* xBRZ-artiger Kantenfilter mit freier Skalierung (eigene Umsetzung nach
       der veroeffentlichten Beschreibung von xBRZ): Farbabstand in YCbCr
       (+ Alpha), Eckentyp je 2x2-Block aus den Gradienten der beiden
       Diagonalen (keiner/normal/dominant, Schwelle 3,6), dann je Ecke des
       Texels eine Mischregion: Diagonale (x+y > 1,5), flache/steile Linie
       (Steigung 1:2 durch die Kantenmitte, Schwelle 2,2) oder runde Ecke.
       Die Region wird analytisch gegen die Position im Texel geprueft und
       ueber eine Ausgabepixelbreite (rho Texel) geglaettet. */
    "float ft_dist(uint pa, uint pb) {\n"
    "  float4 a = ft_un(pa), b = ft_un(pb);\n"
    "  float3 d = a.rgb - b.rgb;\n"
    "  float y = dot(d, float3(0.2627, 0.6780, 0.0593));\n"
    "  float cb = 0.5 / (1.0 - 0.0593) * (d.b - y);\n"
    "  float cr = 0.5 / (1.0 - 0.2627) * (d.r - y);\n"
    "  return sqrt(y * y + cb * cb + cr * cr) + abs(a.a - b.a);\n"
    "}\n"
    "bool ft_eq(uint a, uint b) { return ft_dist(a, b) < 30.0 / 255.0; }\n"
    "bool ft_same(uint a, uint b) { return a == b; }\n"
    /* 2x2-Block f g / j k im 4x4-Kern a..p; Ergebnis (f, g, j, k):
       0 keine, 1 normale, 2 dominante Mischung an der gemeinsamen Ecke. */
    "uint4 ft_pre(uint b, uint c, uint e, uint f, uint g, uint h,\n"
    "             uint i, uint j, uint k, uint l, uint n, uint o) {\n"
    "  uint4 r = uint4(0u, 0u, 0u, 0u);\n"
    "  if ((ft_same(f, g) && ft_same(j, k)) || (ft_same(f, j) && ft_same(g, k))) return r;\n"
    "  float jg = ft_dist(i, f) + ft_dist(f, c) + ft_dist(n, k) + ft_dist(k, h) + 4.0 * ft_dist(j, g);\n"
    "  float fk = ft_dist(e, j) + ft_dist(j, o) + ft_dist(b, g) + ft_dist(g, l) + 4.0 * ft_dist(f, k);\n"
    "  if (jg < fk) {\n"
    "    uint t = (3.6 * jg < fk) ? 2u : 1u;\n"
    "    if (!ft_same(f, g) && !ft_same(f, j)) r.x = t;\n"
    "    if (!ft_same(k, j) && !ft_same(k, g)) r.w = t;\n"
    "  } else if (fk < jg) {\n"
    "    uint t = (3.6 * fk < jg) ? 2u : 1u;\n"
    "    if (!ft_same(j, f) && !ft_same(j, k)) r.z = t;\n"
    "    if (!ft_same(g, f) && !ft_same(g, k)) r.y = t;\n"
    "  }\n"
    "  return r;\n"
    "}\n"
    "#define FK(X, Y) K[((Y) + 2) * 5 + (X) + 2]\n"
    "#define FT_BLOCK(X, Y) ft_pre(FK(X + 1, Y), FK(X + 2, Y), FK(X, Y + 1), FK(X + 1, Y + 1),\\\n"
    "  FK(X + 2, Y + 1), FK(X + 3, Y + 1), FK(X, Y + 2), FK(X + 1, Y + 2), FK(X + 2, Y + 2),\\\n"
    "  FK(X + 3, Y + 2), FK(X + 1, Y + 3), FK(X + 2, Y + 3))\n"
    /* Drehung r (0..3, je 90 Grad) eines Versatzes aus dem gedrehten Rahmen
       in den Originalrahmen; Ecke (1,1) des gedrehten Rahmens ist die
       bearbeitete Ecke. */
    "int2 ft_rot(uint r, int2 p) {\n"
    "  if (r == 1u) return int2(-p.y, p.x);\n"
    "  if (r == 2u) return int2(-p.x, -p.y);\n"
    "  if (r == 3u) return int2(p.y, -p.x);\n"
    "  return p;\n"
    "}\n"
    "float2 ft_unrot(uint r, float2 q) {\n"
    "  if (r == 1u) return float2(q.y, -q.x);\n"
    "  if (r == 2u) return float2(-q.x, -q.y);\n"
    "  if (r == 3u) return float2(-q.y, q.x);\n"
    "  return q;\n"
    "}\n"
    /* ct = Eckentypen des Mitteltexels (x: +s+t, y: -s+t, z: +s-t, w: -s-t) */
    "uint ft_ct(int2 c, uint4 ct) {\n"
    "  if (c.x > 0) return (c.y > 0) ? ct.x : ct.z;\n"
    "  return (c.y > 0) ? ct.y : ct.w;\n"
    "}\n"
    /* Kernindex des gedrehten Versatzes (x, y); als Makro, damit kein
       Array kopiert wird (ein Funktionsparameter float4 K[25] kostete je
       Aufruf eine Kopie im lokalen Speicher, gemessen: Titel 75 -> 27
       Host-fps im deterministischen Lauf). */
    "#define FKR(R, X, Y) K[ft_ki(R, X, Y)]\n"
    "int ft_ki(uint r, int x, int y) {\n"
    "  int2 o = ft_rot(r, int2(x, y));\n"
    "  return (o.y + 2) * 5 + o.x + 2;\n"
    "}\n"
    "float4 ft_xbrz(uint unit, float2 p, float rho, int w, int h, int4 rc, uint fl) {\n"
    "  float2 p0 = floor(p);\n"
    "  int2 c0 = (int2)p0;\n"
    "  float2 fr = p - p0;\n"
    "  uint K[25];\n"
    /* Erst die 3x3-Nachbarschaft: ist sie einfarbig, gibt es an keiner
       Ecke des Mitteltexels eine Mischung (jeder 2x2-Block besteht aus
       gleichen Texeln) -> Texel unveraendert, ohne die aeusseren Texel. */
    "  bool flat = true;\n"
    "  [unroll] for (int y3 = -1; y3 <= 1; y3++)\n"
    "    [unroll] for (int x3 = -1; x3 <= 1; x3++)\n"
    "      FK(x3, y3) = ft_texp(unit, c0.x + x3, c0.y + y3, w, h, rc, fl);\n"
    "  [unroll] for (int k3 = 0; k3 < 9; k3++)\n"
    "    flat = flat && ft_same(K[(k3 / 3 + 1) * 5 + k3 % 3 + 1], FK(0, 0));\n"
    "  [branch] if (flat) return ft_un(FK(0, 0));\n"
    "  [unroll] for (int k = 0; k < 25; k++) {\n"
    "    int x = k % 5 - 2, y = k / 5 - 2;\n"
    "    if (abs(x) == 2 || abs(y) == 2)\n"
    "      K[k] = (abs(x) == 2 && abs(y) == 2) ? 0u\n"
    "             : ft_texp(unit, c0.x + x, c0.y + y, w, h, rc, fl);\n"
    "  }\n"
    "  uint4 ct = uint4(FT_BLOCK(-1, -1).x, FT_BLOCK(-2, -1).y,\n"
    "                   FT_BLOCK(-1, -2).z, FT_BLOCK(-2, -2).w);\n"
    "  uint e = FK(0, 0);\n"
    "  float4 res = ft_un(e);\n"
    "  [branch] if (all(ct == 0u)) return res;\n"
    "  float aa = 1.0 / max(rho, 1.0 / 64.0);\n"
    "  [unroll] for (uint r = 0u; r < 4u; r++) {\n"
    "    uint br = ft_ct(ft_rot(r, int2(1, 1)), ct);\n"
    "    if (br == 0u) continue;\n"
    "    uint tr = ft_ct(ft_rot(r, int2(1, -1)), ct);\n"
    "    uint bl = ft_ct(ft_rot(r, int2(-1, 1)), ct);\n"
    "    uint b = FKR(r, 0, -1), c = FKR(r, 1, -1), d = FKR(r, -1, 0);\n"
    "    uint f = FKR(r, 1, 0), g = FKR(r, -1, 1), hh = FKR(r, 0, 1);\n"
    "    uint i = FKR(r, 1, 1);\n"
    "    bool lb = true;\n"
    "    if (br >= 2u) lb = true;\n"
    "    else if (tr != 0u && !ft_eq(e, g)) lb = false;\n"
    "    else if (bl != 0u && !ft_eq(e, c)) lb = false;\n"
    "    else if (!ft_eq(e, i) && ft_eq(g, hh) && ft_eq(hh, i) && ft_eq(i, f) && ft_eq(f, c)) lb = false;\n"
    "    uint px = (ft_dist(e, f) <= ft_dist(e, hh)) ? f : hh;\n"
    "    float2 q = ft_unrot(r, fr - 0.5) + 0.5;\n"
    "    float sd;\n"
    "    if (lb) {\n"
    "      float fg = ft_dist(f, g), hc = ft_dist(hh, c);\n"
    "      bool shallow = 2.2 * fg <= hc && !ft_same(e, g) && !ft_same(d, g);\n"
    "      bool steep = 2.2 * hc <= fg && !ft_same(e, c) && !ft_same(b, c);\n"
    "      float s1 = (0.5 * q.x + q.y - 1.0) * 0.8944272;\n"
    "      float s2 = (q.x + 0.5 * q.y - 1.0) * 0.8944272;\n"
    "      if (shallow && steep) sd = max(s1, s2);\n"
    "      else if (shallow) sd = s1;\n"
    "      else if (steep) sd = s2;\n"
    "      else sd = (q.x + q.y - 1.5) * 0.7071068;\n"
    "    } else {\n"
    "      sd = min(length(q - 0.5) - 0.5, min(q.x, q.y) - 0.5);\n"
    "    }\n"
    "    res = lerp(res, ft_un(px), saturate(0.5 + sd * aa));\n"
    "  }\n"
    "  return res;\n"
    "}\n"
    /* "sharp": fuer weichgezeichnet gespeicherte Bilder (Schriftglyphen,
       Menuegrafik), an denen xBRZ keine Kante findet. Bikubisch vergroessern
       (Mitchell, 4x4 Texel) und den Uebergang danach zwischen oertlichem
       Minimum und Maximum (3x3 je Texel, linear gemischt) wieder steil
       stellen, umso staerker, je groesser ein Texel erscheint. Der Kanal mit
       dem groessten Hub fuehrt, die anderen folgen gleich- oder gegensinnig:
       einzeln geschaerft entstuenden Farbflecken. Kanaele
       mit weniger als 24/255 Hub bleiben zunehmend unversteilt: sanfte
       Verlaeufe bekommen keine Stufen. */
    "float4 ft_cub(float a) {\n"
    "  float4 x = float4(1.0 + a, a, 1.0 - a, 2.0 - a);\n"
    "  float4 n = ((7.0 * x - 12.0) * x * x + 16.0 / 3.0) / 6.0;\n"
    "  float4 f = (((-7.0 / 3.0) * x + 12.0) * x * x - 20.0 * x + 32.0 / 3.0) / 6.0;\n"
    "  return float4(f.x, n.y, n.z, f.w);\n"
    "}\n"
    "float4 ft_bsp(float a) {\n"
    "  float b = 1.0 - a;\n"
    "  return float4(b * b * b, (3.0 * a - 6.0) * a * a + 4.0, (3.0 * b - 6.0) * b * b + 4.0, a * a * a) / 6.0;\n"
    "}\n"
    "float4 ft_sharp(uint unit, float2 p, float rho, int w, int h, int4 rc, uint fl) {\n"
    "  float2 f = p - 0.5, f0 = floor(f), a = f - f0;\n"
    "  int2 i0 = (int2)f0;\n"
    "  uint K[16];\n"
    "  bool flat = true;\n"
    "  [unroll] for (int k = 0; k < 16; k++) {\n"
    "    K[k] = ft_texp(unit, i0.x + k % 4 - 1, i0.y + k / 4 - 1, w, h, rc, fl);\n"
    "    flat = flat && K[k] == K[0];\n"
    "  }\n"
    "  [branch] if (flat) return ft_un(K[0]);\n"
    "  float4 wx = ft_cub(a.x), wy = ft_cub(a.y);\n"
    "  float4 v = 0.0, lo = 0.0, hi = 0.0;\n"
    /* zweite, nie negative Gewichtung (B-Spline) nur fuer die Farbe an
       Alphakanten: durch das Alpha der ersten waere dort nicht teilbar */
    "  float4 bx = ft_bsp(a.x), by = ft_bsp(a.y), vb = 0.0;\n"
    "  float3 cn = 1.0, cx = 0.0;\n"
    "  [unroll] for (int m = 0; m < 16; m++) {\n"
    "    float4 q = ft_un(K[m]);\n"
    "    float3 sc = q.rgb / ft_w(q.a);\n"
    "    cn = min(cn, sc); cx = max(cx, sc);\n"
    "    v += q * (wx[m % 4] * wy[m / 4]);\n"
    "    vb += q * (bx[m % 4] * by[m / 4]);\n"
    "  }\n"
    "  [unroll] for (int c = 0; c < 4; c++) {\n"
    "    float4 mn = 1.0, mx = 0.0;\n"
    "    [unroll] for (int j = 0; j < 9; j++) {\n"
    "      float4 t = ft_un(K[(c / 2 + j / 3) * 4 + c % 2 + j % 3]);\n"
    "      mn = min(mn, t); mx = max(mx, t);\n"
    "    }\n"
    "    float wc = ((c % 2) ? a.x : 1.0 - a.x) * ((c / 2) ? a.y : 1.0 - a.y);\n"
    "    lo += mn * wc; hi += mx * wc;\n"
    "  }\n"
    /* Farbe relativ zur oertlichen Deckkraft, sonst bliebe bei kleinem
       Alpha jede Farbkante unter der Schwelle */
    "  float4 nn = float4((float3)ft_w(hi.a), 1.0);\n"
    "  float3 sm = vb.rgb / ft_w(vb.a);\n"
    "  v /= nn; lo /= nn; hi /= nn;\n"
    "  float4 d = hi - lo;\n"
    "  float4 t0 = saturate((v - lo) / max(d, 1.0 / 1024.0));\n"
    "  float2 rg = (d.r >= d.g) ? float2(d.r, t0.r) : float2(d.g, t0.g);\n"
    "  float2 ba = (d.b >= d.a) ? float2(d.b, t0.b) : float2(d.a, t0.a);\n"
    "  float tm = (rg.x >= ba.x) ? rg.y : ba.y;\n"
    "  float t1 = saturate((tm - 0.5) * (1.0 + 1.3 * (1.0 - rho)) + 0.5);\n"
    "  t1 = t1 * t1 * (3.0 - 2.0 * t1);\n"
    "  float4 sg = (abs(t0 - tm) <= abs(1.0 - t0 - tm) + 1.0 / 1024.0) ? 1.0 : -1.0;\n"
    "  float4 e = clamp(v + sg * d * (t1 - tm), min(lo, v), max(hi, v));\n"
    "  e = lerp(v, e, saturate(d * (255.0 / 24.0))) * nn;\n"
    "  e.a = saturate(e.a);\n"
    /* An Kanten der Deckkraft nur diese versteilen: die Farbe bleibt die
       geglaettete, sonst entstuende ein dunkler Rand. */
    "  float3 col = lerp(e.rgb / ft_w(e.a), sm, ft_m * saturate(4.0 * d.a / nn.x));\n"
    "  return float4(clamp(col, cn, cx) * ft_w(e.a), e.a);\n"
    "}\n"
    /* Vierfaches Bild (hw_upscale.c), trilinear: Stufe 0 bei 4 Pixeln je
       Texel, 2 bei einem. Wiederholt die Textur, uebernimmt das der Sampler,
       sonst bleibt die Lage eine halbe Pixelbreite der groeberen Stufe
       innerhalb des gezeigten Ausschnitts. */
    "float2 ft_uplim(uint wm, float v, float n, float lo, float hi, bool cl, float e) {\n"
    "  if (cl) v = clamp(v, lo + e, max(hi - e, lo + e));\n"
    "  if (wm == 2u) return v;\n"
    "  if (wm == 3u) { v = fmod(v, 2.0 * n); if (v < 0.0) v += 2.0 * n; if (v > n) v = 2.0 * n - v; }\n"
    "  return clamp(v, e, n - e);\n"
    "}\n"
    "float4 ft_net(uint unit, float2 p, float rho, float2 sz, int4 rc, uint fl) {\n"
    "  float l = clamp(log2(max(rho * 4.0, 1.0)), 0.0, 2.0);\n"
    "  float e = 0.125 * exp2(ceil(l));\n"
    "  p.x = ft_uplim(k_tex0[unit].z, p.x, sz.x, (float)rc.x, (float)rc.z + 1.0, (fl & 1u) != 0u, e).x;\n"
    "  p.y = ft_uplim(k_tex0[unit].w, p.y, sz.y, (float)rc.y, (float)rc.w + 1.0, (fl & 2u) != 0u, e).x;\n"
    "  float2 q = float2(p.x / sz.x, 1.0 - p.y / sz.y);\n"
    "  if (unit == 0u) return up0.SampleLevel(smp_up, q, l);\n"
    "  if (unit == 1u) return up1.SampleLevel(smp_up, q, l);\n"
    "  return up2.SampleLevel(smp_up, q, l);\n"
    "}\n"
    /* Gefiltertes Sampling: nur 2D-Texturen, nur wenn ein Texel groesser
       als ein Ausgabepixel ist (Vergroesserung, rho < 1). Filter nach
       f_cfg.x (1 linear, 2 xbrz, 3 sharp; 4 net und 5 soft, bis das
       vierfache Bild da ist: sharp bzw. linear). Ausnahme: vergroessert das Spiel die
       Textur schon in nativer Aufloesung (rho * Skala < 1) und verlangt
       dafuer lineare Filterung (0x83 Bit 1), wird bilinear gefiltert wie
       auf der Konsole; was nativ 1:1 erscheint (Schrift, 2D-Grafik), bekommt
       den gewaehlten Filter. Randfarbe (ClampToBorder ausserhalb) bleibt
       wie nativ. f_cfg.y = Skala. */
    "uint4 sample_filt(uint unit, float2 uv, float2 dx, float2 dy, int4 rc, uint rfl) {\n"
    "  uint4 c0 = k_tex0[unit];\n"
    "  uint4 c1 = k_tex1[unit];\n"
    "  uint4 c2 = k_tex2[unit];\n"
    "  int w = (int)c0.x, h = (int)c0.y;\n"
    "  float2 sz = float2((float)max(w, 1), (float)max(h, 1));\n"
    "  float rho = max(length(dx * sz), length(dy * sz));\n"
    "  float2 p = uv * sz;\n"
    "  bool bs = (c0.z == 1u) ? (p.x < 0.0 || p.x >= sz.x) : (c0.z == 5u && p.x >= sz.x);\n"
    "  bool bt = (c0.w == 1u) ? (p.y < 0.0 || p.y >= sz.y) : (c0.w == 5u && p.y >= sz.y);\n"
    "  bool use = f_cfg.x != 0u && c1.y != 0u && c1.w == 0u && c2.x != 0u &&\n"
    "             w > 0 && h > 0 && rho < 1.0 && !bs && !bt;\n"
    /* [branch] statt ?: bzw. abgeflachter Verzweigung: HLSL wertet beim ?:
       beide Seiten aus (linear kostete sonst so viel wie xbrz). */
    "  [branch] if (!use) return sample_unit(unit, uv);\n"
    "  uint fl = (rfl >> (2u * unit)) & 3u;\n"
    "  [branch] if ((f_up.x >> unit) & 1u)\n"
    "    return (uint4)round(saturate(ft_net(unit, p, rho, sz, rc, fl)) * 255.0);\n"
    /* 6: nur Bilder aus einem Texturpaket, der Rest bleibt nativ */
    "  [branch] if (f_cfg.x == 6u) return sample_unit(unit, uv);\n"
    "  ft_m = (float)c2.z;\n"
    "  float4 r;\n"
    "  [branch] if ((c2.y != 0u && rho * (float)f_cfg.y < 0.99) || f_cfg.x == 1u || f_cfg.x == 5u)\n"
    "    r = ft_linear(unit, p, w, h, rc, fl);\n"
    "  else [branch] if (f_cfg.x >= 3u) r = ft_sharp(unit, p, rho, w, h, rc, fl);\n"
    "  else r = ft_xbrz(unit, p, rho, w, h, rc, fl);\n"
    "  float3 rgb = r.rgb / ft_w(r.a);\n"
    "  return (uint4)round(saturate(float4(rgb, r.a)) * 255.0);\n"
    "}\n"
    /* Alle drei Einheiten in einer Schleife (der Filter steht so nur einmal
       im Bytecode; ausgerollt scheitert fxc am allgemeinen Shader).
       Ableitungen vorher, ausserhalb jeder Verzweigung. */
    "void ft_all(PSIn i, out uint4 r[3]) {\n"
    "  float2 uv[3] = { i.uv0, i.uv1, i.uv2 };\n"
    "  float2 dx[3] = { ddx(i.uv0), ddx(i.uv1), ddx(i.uv2) };\n"
    "  float2 dy[3] = { ddy(i.uv0), ddy(i.uv1), ddy(i.uv2) };\n"
    "  int4 rc[3] = { i.rc0, i.rc1, i.rc2 };\n"
    "  SP_LOOP for (uint u = 0u; u < 3u; u++)\n"
    "    r[u] = sample_filt(u, uv[u], dx[u], dy[u], rc[u], i.rfl);\n"
    "}\n"
    "#define PS_IN PSIn\n"
    "#define FT_PREPARE uint4 ftr[3]; ft_all(i, ftr);\n"
    "#define SAMPLE_UNIT(U, UV, RC) ftr[U]\n"
    "#else\n"
    "#define PS_IN VSOut\n"
    "#define FT_PREPARE\n"
    "#define SAMPLE_UNIT(U, UV, RC) sample_unit(U, UV)\n"
    "#endif\n"
    "uint3 cmod(uint m, uint4 s) {\n"
    "  if (m == 0) return s.rgb;\n"
    "  if (m == 1) return 255u - s.rgb;\n"
    "  if (m == 2) return s.aaa;\n"
    "  if (m == 3) return 255u - s.aaa;\n"
    "  if (m == 4) return s.rrr;\n"
    "  if (m == 5) return 255u - s.rrr;\n"
    "  if (m == 8) return s.ggg;\n"
    "  if (m == 9) return 255u - s.ggg;\n"
    "  if (m == 12) return s.bbb;\n"
    "  if (m == 13) return 255u - s.bbb;\n"
    "  return uint3(0, 0, 0);\n"
    "}\n"
    "uint amod(uint m, uint4 s) {\n"
    "  if (m == 0) return s.a;\n"
    "  if (m == 1) return 255u - s.a;\n"
    "  if (m == 2) return s.r;\n"
    "  if (m == 3) return 255u - s.r;\n"
    "  if (m == 4) return s.g;\n"
    "  if (m == 5) return 255u - s.g;\n"
    "  if (m == 6) return s.b;\n"
    "  if (m == 7) return 255u - s.b;\n"
    "  return 0u;\n"
    "}\n"
    "uint3 ccomb(uint op, uint3 a, uint3 b, uint3 c) {\n"
    "  if (op == 0) return a;\n"
    "  if (op == 1) return a * b / 255u;\n"
    "  if (op == 2) return min(a + b, 255u);\n"
    "  if (op == 3) { int3 v = (int3)(a + b) - 128; return (uint3)clamp(v, 0, 255); }\n"
    "  if (op == 4) return (a * c + b * (255u - c)) / 255u;\n"
    "  if (op == 5) return (a > b) ? (a - b) : uint3(0, 0, 0);\n"
    "  if (op == 6 || op == 7) {\n"
    "    int3 d = ((int3)a * 2 - 255) * ((int3)b * 2 - 255);\n"
    "    int r = (d.x + 128) / 256 + (d.y + 128) / 256 + (d.z + 128) / 256;\n"
    "    r = clamp(r, 0, 255);\n"
    "    return uint3((uint)r, (uint)r, (uint)r);\n"
    "  }\n"
    "  if (op == 8) return min((a * b + 255u * c) / 255u, 255u);\n"
    "  if (op == 9) return min(a + b, 255u) * c / 255u;\n"
    "  return uint3(0, 0, 0);\n"
    "}\n"
    "uint acomb(uint op, uint a, uint b, uint c) {\n"
    "  if (op == 0) return a;\n"
    "  if (op == 1) return a * b / 255u;\n"
    "  if (op == 2) return min(a + b, 255u);\n"
    "  if (op == 3) { int v = (int)a + (int)b - 128; return (uint)clamp(v, 0, 255); }\n"
    "  if (op == 4) return (a * c + b * (255u - c)) / 255u;\n"
    "  if (op == 5) return (a > b) ? (a - b) : 0u;\n"
    "  if (op == 8) return min((a * b + 255u * c) / 255u, 255u);\n"
    "  if (op == 9) return min(a + b, 255u) * c / 255u;\n"
    "  return 0u;\n"
    "}\n"
    "uint4 tev_src(uint src, uint4 prim, uint4 pfc, uint4 sfc,\n"
    "              uint4 t0, uint4 t1, uint4 t2, uint4 prevbuf,\n"
    "              uint4 cst, uint4 prev) {\n"
    "  if (src == 0) return prim;\n"
    "  if (src == 1) return pfc;\n"
    "  if (src == 2) return sfc;\n"
    "  if (src == 3) return t0;\n"
    "  if (src == 4) return t1;\n"
    "  if (src == 5) return t2;\n"
    "  if (src == 13) return prevbuf;\n"
    "  if (src == 14) return cst;\n"
    "  if (src == 15) return prev;\n"
    "  return uint4(0, 0, 0, 0);\n"
    "}\n"
    "uint logic_op(uint s, uint d, uint op) {\n"
    "  if (op == 0u) return 0u;\n"
    "  if (op == 1u) return s & d;\n"
    "  if (op == 2u) return s & (~d & 0xFFu);\n"
    "  if (op == 3u) return s;\n"
    "  if (op == 4u) return 255u;\n"
    "  if (op == 5u) return (~s) & 0xFFu;\n"
    "  if (op == 6u) return d;\n"
    "  if (op == 7u) return (~d) & 0xFFu;\n"
    "  if (op == 8u) return (~(s & d)) & 0xFFu;\n"
    "  if (op == 9u) return (s | d) & 0xFFu;\n"
    "  if (op == 10u) return (~(s | d)) & 0xFFu;\n"
    "  if (op == 11u) return (s ^ d) & 0xFFu;\n"
    "  if (op == 12u) return (~(s ^ d)) & 0xFFu;\n"
    "  if (op == 13u) return ((~s) & d) & 0xFFu;\n"
    "  if (op == 14u) return (s | (~d)) & 0xFFu;\n"
    "  return ((~s) | d) & 0xFFu;\n"
    "}\n"
    "uint blend_factor(uint f, uint ch, uint4 src, uint4 dst, uint4 cst) {\n"
    "  uint cc = (cst >> (8u * ch)) & 0xFFu;\n"
    "  uint ca = (cst >> 24) & 0xFFu;\n"
    "  if (f == 0u) return 0u;\n"
    "  if (f == 1u) return 255u;\n"
    "  if (f == 2u) return src[ch];\n"
    "  if (f == 3u) return 255u - src[ch];\n"
    "  if (f == 4u) return dst[ch];\n"
    "  if (f == 5u) return 255u - dst[ch];\n"
    "  if (f == 6u) return src.a;\n"
    "  if (f == 7u) return 255u - src.a;\n"
    "  if (f == 8u) return dst.a;\n"
    "  if (f == 9u) return 255u - dst.a;\n"
    "  if (f == 10u) return cc;\n"
    "  if (f == 11u) return 255u - cc;\n"
    "  if (f == 12u) return ca;\n"
    "  if (f == 13u) return 255u - ca;\n"
    "  if (f == 14u) return (ch == 3u) ? 255u : min(src.a, 255u - dst.a);\n"
    "  return src[ch];\n"
    "}\n"
    "int blend_eq(uint eq, int s, int d) {\n"
    "  if (eq == 1u) return (s - d) / 255;\n"
    "  if (eq == 2u) return (d - s) / 255;\n"
    "  if (eq == 3u) return (min(s, d)) / 255;\n"
    "  if (eq == 4u) return (max(s, d)) / 255;\n"
    "  return (s + d) / 255;\n"
    "}\n"
    "/* ---- Fragment-Lighting: p_compute_fragments (gpu.c) Schritt fuer Schritt */\n"
    "float lut_get(uint l, uint idx, float delta) {\n"
    "  float2 e = g_lut.Load((int)(l * 256u + (idx & 255u)));\n"
    "  return e.x + e.y * delta;\n"
    "}\n"
    "float3 safe_norm(float3 v) {\n"
    "  float l = sqrt(dot(v, v));\n"
    "  return (l != 0.0) ? v / l : v;\n"
    "}\n"
    "float3 qrot(float4 q, float3 v) {\n"
    "  float3 t = cross(q.xyz, v) + v * q.w;\n"
    "  return v + 2.0 * cross(q.xyz, t);\n"
    "}\n"
    "uint4 pick_tex(uint s, uint4 t0, uint4 t1, uint4 t2) {\n"
    "  if (s == 0u) return t0;\n"
    "  if (s == 1u) return t1;\n"
    "  if (s == 2u) return t2;\n"
    "  return uint4(0, 0, 0, 0);\n"
    "}\n"
    "float lut_sample(uint slot, uint lut, uint lcfg, float3 N, float3 H, float3 V,\n"
    "                 float3 L, float3 S, float3 T) {\n"
    "  uint inp = (l_in.x >> (4u * slot)) & 7u;\n"
    "  float r = 0.0;\n"
    "  if (inp == 0u) r = dot(N, safe_norm(H));\n"
    "  else if (inp == 1u) r = dot(V, safe_norm(H));\n"
    "  else if (inp == 2u) r = dot(N, V);\n"
    "  else if (inp == 3u) r = dot(L, N);\n"
    "  else if (inp == 4u) r = dot(L, S);\n"
    "  else if (inp == 5u && l_cfg.z == 8u) {\n"
    "    float3 nh = safe_norm(H);\n"
    "    float3 pr = nh - N * dot(N, nh);\n"
    "    r = dot(pr, T);\n"
    "  }\n"
    "  uint idx;\n"
    "  float delta;\n"
    "  if (((l_in.y >> slot) & 1u) != 0u) {\n"
    "    if ((lcfg & 2u) != 0u) r = abs(r);\n"
    "    else if (r < 0.0) r = 0.0;\n"
    "    float f = clamp(floor(r * 256.0), 0.0, 255.0);\n"
    "    idx = (uint)f;\n"
    "    delta = r * 256.0 - f;\n"
    "  } else {\n"
    "    float f = clamp(floor(r * 128.0), -128.0, 127.0);\n"
    "    int si = (int)f;\n"
    "    delta = r * 128.0 - f;\n"
    "    idx = ((uint)si) & 255u;\n"
    "  }\n"
    "  return l_scl[slot >> 2][slot & 3u] * lut_get(lut, idx, delta);\n"
    "}\n"
    "void light_frag(float4 quat_in, float3 view, uint4 t0, uint4 t1, uint4 t2,\n"
    "                out uint4 pfc, out uint4 sfc) {\n"
    "  uint c0 = l_cfg.x;\n"
    "  float4 q = quat_in;\n"
    "  float ql = sqrt(dot(q, q));\n"
    "  if (ql != 0.0) q = q / ql;\n"
    "  float4 shadow = float4(1.0, 1.0, 1.0, 1.0);\n"
    "  if ((c0 & 1u) != 0u) {\n"
    "    shadow = (float4)pick_tex((c0 >> 24) & 3u, t0, t1, t2) / 255.0;\n"
    "    if ((c0 & (1u << 18)) != 0u) shadow = 1.0 - shadow;\n"
    "  }\n"
    "  float3 sn = float3(0.0, 0.0, 0.0), st = float3(0.0, 0.0, 0.0);\n"
    "  uint bump = (c0 >> 28) & 3u;\n"
    "  if (bump != 0u) {\n"
    "    float3 pert = (float3)pick_tex((c0 >> 22) & 3u, t0, t1, t2).rgb / 127.5 - 1.0;\n"
    "    if (bump == 1u) {\n"
    "      if ((c0 & (1u << 30)) == 0u) {\n"
    "        float z2 = 1.0 - (pert.x * pert.x + pert.y * pert.y);\n"
    "        pert.z = sqrt(z2 > 0.0 ? z2 : 0.0);\n"
    "      }\n"
    "      sn = pert;\n"
    "      st = float3(1.0, 0.0, 0.0);\n"
    "    } else if (bump == 2u) {\n"
    "      sn = float3(0.0, 0.0, 1.0);\n"
    "      st = pert;\n"
    "    }\n"
    "  } else {\n"
    "    sn = float3(0.0, 0.0, 1.0);\n"
    "    st = float3(1.0, 0.0, 0.0);\n"
    "  }\n"
    "  float3 N = qrot(q, sn);\n"
    "  float3 T = qrot(q, st);\n"
    "  float3 V = safe_norm(view);\n"
    "  float4 dsum = float4(0.0, 0.0, 0.0, 1.0);\n"
    "  float4 ssum = float4(0.0, 0.0, 0.0, 1.0);\n"
    "  SP_LOOP for (uint li = 0u; li < l_cfg.w; li++) {\n"
    "    uint lcfg = L_CFG(li), num = l_flag[li].y, en = L_EN(li);\n"
    "    float3 lv = ((lcfg & 1u) != 0u) ? l_pos[li].xyz : l_pos[li].xyz + view;\n"
    "    float len = sqrt(dot(lv, lv));\n"
    "    if (len != 0.0) lv = lv / len;\n"
    "    float3 hv = V + lv;\n"
    "    float3 S = l_spot[li].xyz;\n"
    "    float dist = 1.0, spot = 1.0, d0 = 1.0, d1 = 1.0;\n"
    "    if ((en & 1u) != 0u) {\n"
    "      float sl = saturate(l_dist[li].x * len + l_dist[li].y);\n"
    "      float f = clamp(floor(sl * 256.0), 0.0, 255.0);\n"
    "      dist = lut_get(16u + num, (uint)f, sl * 256.0 - f);\n"
    "    }\n"
    "    if ((en & 2u) != 0u) spot = lut_sample(0u, 8u + num, lcfg, N, hv, V, lv, S, T);\n"
    "    if ((en & 4u) != 0u) d0 = lut_sample(1u, 0u, lcfg, N, hv, V, lv, S, T);\n"
    "    float3 s0 = d0 * l_spec0[li].rgb;\n"
    "    float3 refl;\n"
    "    refl.r = ((en & 128u) != 0u) ? lut_sample(4u, 6u, lcfg, N, hv, V, lv, S, T) : 1.0;\n"
    "    refl.g = ((en & 256u) != 0u) ? lut_sample(5u, 5u, lcfg, N, hv, V, lv, S, T) : refl.r;\n"
    "    refl.b = ((en & 512u) != 0u) ? lut_sample(6u, 4u, lcfg, N, hv, V, lv, S, T) : refl.r;\n"
    "    if ((en & 8u) != 0u) d1 = lut_sample(2u, 1u, lcfg, N, hv, V, lv, S, T);\n"
    "    float3 s1 = d1 * refl * l_spec1[li].rgb;\n"
    "    if ((en & 16u) != 0u) {\n"
    "      float fr = lut_sample(3u, 3u, lcfg, N, hv, V, lv, S, T);\n"
    "      if ((c0 & 4u) != 0u) dsum.a = fr;\n"
    "      if ((c0 & 8u) != 0u) ssum.a = fr;\n"
    "    }\n"
    "    float dp = dot(lv, N);\n"
    "    if ((lcfg & 2u) != 0u) dp = abs(dp);\n"
    "    else if (dp < 0.0) dp = 0.0;\n"
    "    float clampf = 1.0;\n"
    "    if ((c0 & (1u << 27)) != 0u) clampf = (dp == 0.0) ? 0.0 : 1.0;\n"
    "    if ((lcfg & 0xCu) != 0u) {\n"
    "      float g = dot(hv, hv);\n"
    "      g = (g == 0.0) ? 0.0 : min(dp / g, 1.0);\n"
    "      if ((lcfg & 4u) != 0u) s0 = s0 * g;\n"
    "      if ((lcfg & 8u) != 0u) s1 = s1 * g;\n"
    "    }\n"
    "    float3 sp = ((en & 32u) != 0u) ? shadow.rgb : float3(1.0, 1.0, 1.0);\n"
    "    float3 ss = ((en & 64u) != 0u) ? shadow.rgb : float3(1.0, 1.0, 1.0);\n"
    "    dsum.rgb += (l_diff[li].rgb * dp * sp + l_amb[li].rgb) * dist * spot;\n"
    "    ssum.rgb += (s0 + s1) * clampf * dist * spot * ss;\n"
    "  }\n"
    "  if ((c0 & (1u << 19)) != 0u) {\n"
    "    if ((c0 & 4u) != 0u) dsum.a *= shadow.a;\n"
    "    if ((c0 & 8u) != 0u) ssum.a *= shadow.a;\n"
    "  }\n"
    "  dsum.rgb += l_gal.rgb;\n"
    "  pfc = (uint4)(saturate(dsum) * 255.0);\n"
    "  sfc = (uint4)(saturate(ssum) * 255.0);\n"
    "}\n"
    "PSOut PSMain(PS_IN i) {\n"
    "  PSOut o;\n"
    "  uint4 prim = (uint4)round(saturate(i.col) * 255.0);\n"
    "  uint4 zero = uint4(0, 0, 0, 0);\n"
    "  uint4 pfc = zero, sfc = zero;\n"
    "  FT_PREPARE\n"
    "  uint4 t0 = SAMPLE_UNIT(0, i.uv0, rc0);\n"
    "  uint4 t1 = SAMPLE_UNIT(1, i.uv1, rc1);\n"
    "  uint4 t2 = SAMPLE_UNIT(2, i.uv2, rc2);\n"
    "  if (l_cfg.w != 0u) light_frag(i.quat, i.vt.xyz, t0, t1, t2, pfc, sfc);\n"
    "  uint4 res = zero;\n"
    "  uint bcol = k_buf.y;\n"
    "  uint4 nxt = uint4(bcol & 0xFFu, (bcol >> 8) & 0xFFu, (bcol >> 16) & 0xFFu, (bcol >> 24) & 0xFFu);\n"
    "  uint4 buffer = zero;\n"
    "  uint buf_in = k_buf.x;\n"
    "  [unroll] for (uint s = 0; s < 6; s++) {\n"
    "    uint4 srcw = k_src[s];\n"
    "    uint4 modw = k_mod[s];\n"
    "    uint4 opsw = k_ops[s];\n"
    "    uint cst = k_cst[s].x;\n"
    "    uint4 cstc = uint4(cst & 0xFFu, (cst >> 8) & 0xFFu, (cst >> 16) & 0xFFu, (cst >> 24) & 0xFFu);\n"
    "    uint scl = k_scl[s].x;\n"
    "    uint cs1 = srcw.x & 15u, cs2 = (srcw.x >> 4) & 15u, cs3 = (srcw.x >> 8) & 15u;\n"
    "    uint as1 = (srcw.x >> 16) & 15u, as2 = (srcw.x >> 20) & 15u, as3 = (srcw.x >> 24) & 15u;\n"
    "    uint cm1 = modw.x & 15u, cm2 = (modw.x >> 4) & 15u, cm3 = (modw.x >> 8) & 15u;\n"
    "    uint am1 = (modw.x >> 12) & 7u, am2 = (modw.x >> 16) & 7u, am3 = (modw.x >> 20) & 7u;\n"
    "    uint cop = opsw.x & 15u, aop = (opsw.x >> 16) & 15u;\n"
    "    uint cshift = scl & 3u, ashift = (scl >> 16) & 3u;\n"
    "    uint cmul = (cshift < 3u) ? (1u << cshift) : 1u;\n"
    "    uint amul = (ashift < 3u) ? (1u << ashift) : 1u;\n"
    "    if (s != 0u && cop == 0u && aop == 0u && cm1 == 0u && am1 == 0u &&\n"
    "        cs1 == 15u && as1 == 15u && cshift == 0u && ashift == 0u &&\n"
    "        ((buf_in & ((1u << (8u + s)) | (1u << (12u + s)))) == 0u))\n"
    "      continue;\n"
    "    if (s == 0u) {\n"
    "      if (cs1 == 15u) cs1 = cs3;\n"
    "      if (cs2 == 15u) cs2 = cs3;\n"
    "    }\n"
    "    uint4 s1 = tev_src(cs1, prim, pfc, sfc, t0, t1, t2, buffer, cstc, res);\n"
    "    uint4 s2 = tev_src(cs2, prim, pfc, sfc, t0, t1, t2, buffer, cstc, res);\n"
    "    uint4 s3 = tev_src(cs3, prim, pfc, sfc, t0, t1, t2, buffer, cstc, res);\n"
    "    uint3 ci = ccomb(cop, cmod(cm1, s1), cmod(cm2, s2), cmod(cm3, s3));\n"
    "    uint ao;\n"
    "    if (cop == 7u) ao = ci.x;\n"
    "    else {\n"
    "      uint4 a1 = tev_src(as1, prim, pfc, sfc, t0, t1, t2, buffer, cstc, res);\n"
    "      uint4 a2 = tev_src(as2, prim, pfc, sfc, t0, t1, t2, buffer, cstc, res);\n"
    "      uint4 a3 = tev_src(as3, prim, pfc, sfc, t0, t1, t2, buffer, cstc, res);\n"
    "      ao = acomb(aop, amod(am1, a1), amod(am2, a2), amod(am3, a3));\n"
    "    }\n"
    "    res = uint4(min(ci * cmul, 255u), min(ao * amul, 255u));\n"
    "    buffer = nxt;\n"
    "    if (s < 4u) {\n"
    "      if (buf_in & (1u << (8u + s))) nxt.rgb = res.rgb;\n"
    "      if (buf_in & (1u << (12u + s))) nxt.a = res.a;\n"
    "    }\n"
    "  }\n"
    "  if (k_param.w > 0.5) {\n"
    "    uint r = (uint)floor(saturate(k_param2.y) * 255.0 + 0.5);\n"
    "    if (!pica_cmp((uint)k_param2.x, res.a, r)) discard;\n"
    "  }\n"
    "#ifdef HW_FIXZ\n"
    "  float d = i.pos.z;\n"
    "#else\n"
    "  float d = (0.0 - i.pos.z) * k_param.x + k_param.y;\n"
    "#endif\n"
    "  d = saturate(d);\n"
    "  float dq = (k_param.z > 0.0) ? floor(d * k_param.z) / k_param2.z : d;\n"
    "  if (k_fog.x == 5u) {\n"
    "    float fog_index = ((k_fog.y != 0u) ? (1.0 - d) : d) * 128.0;\n"
    "    float fi = clamp(floor(fog_index), 0.0, 127.0);\n"
    "    float ff = fog_index - fi;\n"
    "    uint e = k_fog_lut[(uint)fi].x;\n"
    "    int rawdiff = (int)(e & 0x1FFFu);\n"
    "    if ((rawdiff & 0x1000) != 0) rawdiff -= 0x2000;\n"
    "    float fact = saturate((float)((e >> 13) & 0x7FFu) / 2047.0 +\n"
    "                          (float)rawdiff / 2047.0 * ff);\n"
    "    uint3 fc = uint3(k_fog.z & 0xFFu, (k_fog.z >> 8) & 0xFFu, (k_fog.z >> 16) & 0xFFu);\n"
    "    res.rgb = (uint3)floor((float3)res.rgb * fact +\n"
    "                           (1.0 - fact) * (float3)fc);\n"
    "  }\n"
    "  if (k_om.x != 0u || k_om.y != 0u) {\n"
    "    uint4 dst = (uint4)round(tshadow.Load(int3((int2)i.pos.xy, 0)) * 255.0);\n"
    "    if (k_om.x != 0u) {\n"
    "      uint srgb = k_blend.z & 15u, drgb = (k_blend.z >> 8) & 15u;\n"
    "      uint sa = k_blend.w & 15u, da = (k_blend.w >> 8) & 15u;\n"
    "      uint4 cst = uint4(k_om.z & 0xFFu, (k_om.z >> 8) & 0xFFu,\n"
    "                        (k_om.z >> 16) & 0xFFu, (k_om.z >> 24) & 0xFFu);\n"
    "      uint4 outb = res;\n"
    "      [unroll] for (uint k = 0; k < 4u; k++) {\n"
    "        uint sf = (k == 3u) ? sa : srgb;\n"
    "        uint df = (k == 3u) ? da : drgb;\n"
    "        uint eq = (k == 3u) ? k_blend.y : k_blend.x;\n"
    "        int sv = (int)res[k] * (int)blend_factor(sf, k, res, dst, cst);\n"
    "        int dv = (int)dst[k] * (int)blend_factor(df, k, res, dst, cst);\n"
    "        outb[k] = (uint)clamp(blend_eq(eq, sv, dv), 0, 255);\n"
    "      }\n"
    "      res = outb;\n"
    "    }\n"
    "    if (k_om.y != 0u) {\n"
    "      res = uint4(logic_op(res.r, dst.r, k_om.y),\n"
    "                      logic_op(res.g, dst.g, k_om.y),\n"
    "                      logic_op(res.b, dst.b, k_om.y),\n"
    "                      logic_op(res.a, dst.a, k_om.y));\n"
    "    }\n"
    "  }\n"
    "  o.col = float4(res.rgb, res.a) / 255.0;\n"
    "#ifndef HW_FIXZ\n"
    "  o.dep = float4(dq, dq, dq, 1.0);\n"
    "  o.d = dq;\n"
    "#endif\n"
    "  return o;\n"
    "}\n";



static uint32_t p_morton_offset(uint32_t x, uint32_t y, uint32_t bpp) {
    static const uint32_t xlut[8] = {0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15};
    static const uint32_t ylut[8] = {0x00, 0x02, 0x08, 0x0A, 0x20, 0x22, 0x28, 0x2A};
    uint32_t i = xlut[x & 7u] + ylut[y & 7u];
    return (i + (x & ~7u) * 8u) * bpp;
}

static uint32_t fmt_bpp(uint32_t fmt) {
    switch (fmt) {
    case 1: return 3;
    case 2: case 3: case 4: return 2;
    default: return 4;
    }
}

static uint32_t depth_bpp(uint32_t fmt) {
    switch (fmt) {
    case 0: return 2;
    case 2: return 3;
    default: return 4;
    }
}

static uint32_t depth_bits(uint32_t fmt) { return (fmt == 0) ? 16u : 24u; }

static DXGI_FORMAT depth_dxgi(uint32_t fmt) {
    if (fmt == 3) return DXGI_FORMAT_D24_UNORM_S8_UINT;
    if (fmt == 0) return DXGI_FORMAT_D16_UNORM;
    return DXGI_FORMAT_D32_FLOAT;
}

/* Gast-Tiefen-/Stencilpuffer (PICA-Kachelung) in die Staging-Flaeche des
 * D3D-Tiefenziels dekodieren (bzw. zurueck). Byteordnung wie p_depth_get/
 * p_depth_set: D16=2 Byte, D24=3 Byte, D24S8=4 Byte (Stencil im 4. Byte). */
/* Schnellweg (Arbeitspaket 8) fuer ganz adressierbare Puffer mit
 * 8er-Kantenlaengen: je 8er-Kachelzeile liegen die Pixel bei festen
 * Morton-Offsets (tile_xlut). Ergebnis bitgleich zur allgemeinen Schleife
 * mit p_morton_offset; Formate, die nur umsortiert werden (RGBA8 mit
 * Byte-Tausch, D16, D24S8), laufen darueber. */
static const uint32_t tile_xlut[8] = {0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15};
static const uint32_t tile_ylut[8] = {0x00, 0x02, 0x08, 0x0A, 0x20, 0x22, 0x28, 0x2A};
static int tile_fast_ok(const unsigned char *mem, int w, int h, uint32_t bpp, uint32_t size)
{
    return mem != NULL && w > 0 && h > 0 && (w & 7) == 0 && (h & 7) == 0 &&
           (uint64_t)w * (uint64_t)h * bpp <= size;
}
/* Gastadresse der Pixelzeile yp (Zeile y' = h-1-y), Kachel-Spalte 0. */
static size_t tile_row_off(uint32_t yp, uint32_t w, uint32_t bpp)
{
    return ((size_t)(yp & ~7u) * w + tile_ylut[yp & 7u]) * bpp;
}

static void depth_from_guest(const HwDrawState *st, unsigned char *base,
                             uint32_t pitch, int w, int h) {
    uint32_t bpp = depth_bpp(st->depth_format);
    uint32_t maxv = (1u << depth_bits(st->depth_format)) - 1u;
    int x, y;
    if ((st->depth_format == 3u || st->depth_format == 0u) &&
        tile_fast_ok(st->depth_mem, w, h, bpp, st->depth_size)) {
        /* D24S8: Gastwort z | s << 24 == D24_UNORM_S8_UINT; D16 1:1. */
        for (y = 0; y < h; y++) {
            uint32_t yp = (uint32_t)h - 1u - (uint32_t)y;
            const unsigned char *src = st->depth_mem + tile_row_off(yp, (uint32_t)w, bpp);
            unsigned char *row = base + (size_t)y * pitch;
            int tx, k;
            for (tx = 0; tx < w; tx += 8) {
                const unsigned char *tile = src + (size_t)tx * 8u * bpp;
                for (k = 0; k < 8; k++)
                    memcpy(row + (size_t)(tx + k) * bpp, tile + tile_xlut[k] * bpp, bpp);
            }
        }
        return;
    }
    for (y = 0; y < h; y++) {
        uint32_t yp = (uint32_t)h - 1u - (uint32_t)y;
        unsigned char *row = base + (size_t)y * pitch;
        for (x = 0; x < w; x++) {
            uint32_t off = p_morton_offset((uint32_t)x, yp, bpp) +
                           (yp & ~7u) * (uint32_t)w * bpp;
            uint32_t z = maxv, s = 0;
            if (st->depth_mem != NULL && (size_t)off + bpp <= st->depth_size) {
                const unsigned char *p = st->depth_mem + off;
                z = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
                if (st->depth_format != 0u)
                    z |= (uint32_t)p[2] << 16;
                if (st->depth_format == 3u) s = p[3];
            }
            if (st->depth_format == 0u) {
                ((uint16_t *)row)[x] = (uint16_t)z;
            } else if (st->depth_format == 3u) {
                ((uint32_t *)row)[x] = (z & 0xFFFFFFu) | (s << 24);
            } else {
                /* D24 liegt in D3D als D32_FLOAT. Skaliert wird mit 2^24
                 * (Zweierpotenz = in float exakt): z/2^24 ist fuer jedes
                 * z < 2^24 exakt darstellbar, und die Rueckrechnung
                 * f*2^24 in depth_to_guest gewinnt z konstruktiv bitgleich
                 * zurueck (kein 1-LSB-Drift bei unberuehrten Pixeln). */
                ((float *)row)[x] = (float)z / 16777216.0f;
            }
        }
    }
}

static void depth_to_guest(const HwDrawState *st, const unsigned char *base,
                           uint32_t pitch, int w, int h) {
    uint32_t bpp = depth_bpp(st->depth_format);
    int x, y;
    if (st->depth_mem == NULL) return;
    if ((st->depth_format == 3u || st->depth_format == 0u) &&
        tile_fast_ok(st->depth_mem, w, h, bpp, st->depth_size)) {
        /* Umkehrung des Schnellwegs in depth_from_guest (bitgleich zur
           Schleife unten: z und s landen byteweise an denselben Stellen). */
        for (y = 0; y < h; y++) {
            uint32_t yp = (uint32_t)h - 1u - (uint32_t)y;
            unsigned char *dst = st->depth_mem + tile_row_off(yp, (uint32_t)w, bpp);
            const unsigned char *row = base + (size_t)y * pitch;
            int tx, k;
            for (tx = 0; tx < w; tx += 8) {
                unsigned char *tile = dst + (size_t)tx * 8u * bpp;
                for (k = 0; k < 8; k++)
                    memcpy(tile + tile_xlut[k] * bpp, row + (size_t)(tx + k) * bpp, bpp);
            }
        }
        return;
    }
    for (y = 0; y < h; y++) {
        uint32_t yp = (uint32_t)h - 1u - (uint32_t)y;
        const unsigned char *row = base + (size_t)y * pitch;
        for (x = 0; x < w; x++) {
            uint32_t off = p_morton_offset((uint32_t)x, yp, bpp) +
                           (yp & ~7u) * (uint32_t)w * bpp;
            uint32_t z, s = 0;
            if ((size_t)off + bpp > st->depth_size) continue;
            if (st->depth_format == 0u) {
                z = ((const uint16_t *)row)[x];
            } else if (st->depth_format == 3u) {
                uint32_t v = ((const uint32_t *)row)[x];
                z = v & 0xFFFFFFu;
                s = (v >> 24) & 0xFFu;
            } else {
                float f = ((const float *)row)[x];
                /* Exakte Umkehrung von depth_from_guest (Skala 2^24). */
                if (!(f == f)) f = 0.0f;          /* NaN */
                if (f < 0.0f) f = 0.0f;
                if (f > 1.0f) f = 1.0f;
                z = (uint32_t)(f * 16777216.0f);
                if (z > 0xFFFFFFu) z = 0xFFFFFFu;
            }
            /* Wie p_depth_set: D16 = 2 Byte, D24/D24S8 = 3 Byte. */
            st->depth_mem[off] = (unsigned char)(z & 0xFFu);
            st->depth_mem[off + 1u] = (unsigned char)((z >> 8) & 0xFFu);
            if (st->depth_format != 0u)
                st->depth_mem[off + 2u] = (unsigned char)((z >> 16) & 0xFFu);
            if (st->depth_format == 3u)
                st->depth_mem[off + 3u] = (unsigned char)(s & 0xFFu);
        }
    }
}

/* ---- Schattenkopie des Gast-Ziels (hw_list_begin) ---------------------- */

static void shadow_invalidate(void) {
    g_sh_valid = 0;
    g_sh_color_len = 0;
    g_sh_depth_len = 0;
}

static int shadow_reserve(unsigned char **buf, uint32_t *cap, uint32_t need) {
    unsigned char *p;
    if (*cap >= need) return 1;
    p = (unsigned char *)realloc(*buf, need);
    if (!p) return 0;
    *buf = p;
    *cap = need;
    return 1;
}

/* Merkt sich die Gastbytes des aktuellen Ziels. Aufruf nach jedem Flush und
 * nach jedem Neuladen: damit ist die Kopie genau der Stand, den D3D kennt. */
static void shadow_capture(void) {
    uint32_t clen = 0, dlen = 0;
    if (!g_have_state || g_target_w <= 0 || g_target_h <= 0) {
        shadow_invalidate();
        return;
    }
    if (g_state.color_mem != NULL) {
        uint64_t n = (uint64_t)g_target_w * (uint64_t)g_target_h *
                     fmt_bpp(g_state.color_format);
        if (n > g_state.color_size) { shadow_invalidate(); return; }
        clen = (uint32_t)n;
    }
    if (g_state.depth_mem != NULL) {
        uint64_t n = (uint64_t)g_target_w * (uint64_t)g_target_h *
                     depth_bpp(g_state.depth_format);
        if (n > g_state.depth_size) { shadow_invalidate(); return; }
        dlen = (uint32_t)n;
    }
    if (!shadow_reserve(&g_sh_color, &g_sh_color_cap, clen) ||
        !shadow_reserve(&g_sh_depth, &g_sh_depth_cap, dlen)) {
        shadow_invalidate();
        return;
    }
    if (clen) memcpy(g_sh_color, gv(g_state.color_mem), clen);
    if (dlen) memcpy(g_sh_depth, gv(g_state.depth_mem), dlen);
    g_sh_color_len = clen;
    g_sh_depth_len = dlen;
    g_sh_valid = 1;
}

static void color_decode(const unsigned char *m, uint32_t fmt,
                         unsigned char out[4]) {
    out[0] = out[1] = out[2] = out[3] = 0;
    switch (fmt) {
    case 1:
        out[2] = m[0]; out[1] = m[1]; out[0] = m[2]; out[3] = 255;
        break;
    case 2: {
        uint32_t v = m[0] | ((uint32_t)m[1] << 8);
        out[0] = (unsigned char)(((v >> 11) & 0x1Fu) * 255u / 31u);
        out[1] = (unsigned char)(((v >> 6) & 0x1Fu) * 255u / 31u);
        out[2] = (unsigned char)(((v >> 1) & 0x1Fu) * 255u / 31u);
        out[3] = (unsigned char)((v & 1u) ? 255u : 0u);
        break;
    }
    case 3: {
        uint32_t v = m[0] | ((uint32_t)m[1] << 8);
        out[0] = (unsigned char)(((v >> 11) & 0x1Fu) * 255u / 31u);
        out[1] = (unsigned char)(((v >> 5) & 0x3Fu) * 255u / 63u);
        out[2] = (unsigned char)((v & 0x1Fu) * 255u / 31u);
        out[3] = 255;
        break;
    }
    case 4: {
        uint32_t v = m[0] | ((uint32_t)m[1] << 8);
        out[0] = (unsigned char)(((v >> 12) & 0xFu) * 17u);
        out[1] = (unsigned char)(((v >> 8) & 0xFu) * 17u);
        out[2] = (unsigned char)(((v >> 4) & 0xFu) * 17u);
        out[3] = (unsigned char)((v & 0xFu) * 17u);
        break;
    }
    default:
        out[3] = m[0]; out[2] = m[1]; out[1] = m[2]; out[0] = m[3];
        break;
    }
}

static void color_encode(unsigned char *m, uint32_t fmt,
                         const unsigned char in[4]) {
    unsigned r = in[0], g = in[1], b = in[2], a = in[3];
    switch (fmt) {
    case 1:
        m[0] = (unsigned char)b; m[1] = (unsigned char)g; m[2] = (unsigned char)r;
        break;
    case 2: {
        uint32_t v = ((r >> 3) << 11) | ((g >> 3) << 6) | ((b >> 3) << 1) | (a >> 7);
        m[0] = (unsigned char)(v & 0xFFu); m[1] = (unsigned char)(v >> 8);
        break;
    }
    case 3: {
        uint32_t v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
        m[0] = (unsigned char)(v & 0xFFu); m[1] = (unsigned char)(v >> 8);
        break;
    }
    case 4: {
        uint32_t v = ((r >> 4) << 12) | ((g >> 4) << 8) | ((b >> 4) << 4) | (a >> 4);
        m[0] = (unsigned char)(v & 0xFFu); m[1] = (unsigned char)(v >> 8);
        break;
    }
    default:
        m[0] = (unsigned char)a; m[1] = (unsigned char)b;
        m[2] = (unsigned char)g; m[3] = (unsigned char)r;
        break;
    }
}

static int same_target(const HwDrawState *a, const HwDrawState *b) {
    return a->color_mem == b->color_mem && a->color_size == b->color_size &&
           a->color_width == b->color_width && a->color_height == b->color_height &&
           a->color_format == b->color_format && a->depth_mem == b->depth_mem &&
           a->depth_size == b->depth_size && a->depth_format == b->depth_format;
}

static void release_targets(void) {
    if (g_color_srv) { ID3D11ShaderResourceView_Release(g_color_srv); g_color_srv = NULL; }
    if (g_depth_srv) { ID3D11ShaderResourceView_Release(g_depth_srv); g_depth_srv = NULL; }
    if (g_stencil_srv) { ID3D11ShaderResourceView_Release(g_stencil_srv); g_stencil_srv = NULL; }
    g_cur_surf = NULL;
    if (g_color_stage) { ID3D11Texture2D_Release(g_color_stage); g_color_stage = NULL; }
    if (g_color_shadow_srv) { ID3D11ShaderResourceView_Release(g_color_shadow_srv); g_color_shadow_srv = NULL; }
    if (g_color_shadow) { ID3D11Texture2D_Release(g_color_shadow); g_color_shadow = NULL; }
    if (g_color_rtv) { ID3D11RenderTargetView_Release(g_color_rtv); g_color_rtv = NULL; }
    if (g_color_tex) { ID3D11Texture2D_Release(g_color_tex); g_color_tex = NULL; }
    if (g_depth_stage) { ID3D11Texture2D_Release(g_depth_stage); g_depth_stage = NULL; }
    if (g_dsv) { ID3D11DepthStencilView_Release(g_dsv); g_dsv = NULL; }
    if (g_depth_dsv_tex) { ID3D11Texture2D_Release(g_depth_dsv_tex); g_depth_dsv_tex = NULL; }
    g_target_w = g_target_h = 0;
    g_pend_id[0] = g_pend_id[1] = 0;
}

/* ---- Zielcache (Arbeitspaket 8) ----------------------------------------
 * Wechselt das Spiel zwischen Zielen (im 3D-Dialog je Halbbild: Figuren-
 * Zwischenziel 512x800 <-> Bildschirm), legte create_targets bisher alle
 * D3D-Ressourcen neu an und dekodierte Farbe und Tiefe vollstaendig aus dem
 * Gast. Jetzt bleiben die zuletzt benutzten Ziele samt Schattenkopie der
 * Gastbytes (wie fuer hw_list_begin) erhalten. Beim Zurueckwechseln:
 *   - Gastbytes gleich der Schattenkopie und GPU-Inhalt == Gast (nach dem
 *     Rueckschreiben, nichts verworfen): weiterrendern ohne Laden;
 *   - sonst die vorhandenen Texturen neu aus dem Gast fuellen.
 * Weiterrendern ist bitgleich zum Neuladen, weil der Rueckweg verlustfrei
 * ist: Farbe nur RGBA8 (UNORM8 <-> Gastbytes 1:1), Tiefe D16/D24S8 als
 * UNORM bzw. D24 als D32_FLOAT mit z/2^24 (der Shader schreibt genau diese
 * quantisierten Werte, depth_to_guest/depth_from_guest sind invers). Andere
 * Farbformate und Ziele ohne Tiefenpuffer werden immer neu geladen.
 * Im 3D-Dialog greift das Behalten nicht (das Spiel loescht beide Ziele vor
 * jedem Zeichnen per MemoryFill); dort spart der Cache das Anlegen der
 * D3D-Ressourcen bei jedem Wechsel. */
typedef struct {
    int used;
    HwDrawState st;                 /* Zielfelder (same_target) */
    int scale;
    int content_ok;                 /* GPU-Inhalt == Schattenkopie */
    unsigned long long last_use;
    ID3D11Texture2D *color_tex, *color_shadow, *color_stage, *depth_tex, *depth_stage;
    ID3D11RenderTargetView *color_rtv;
    ID3D11ShaderResourceView *color_srv, *color_shadow_srv, *depth_srv, *stencil_srv;
    ID3D11DepthStencilView *dsv;
    unsigned char *sh_color, *sh_depth;
    uint32_t sh_color_cap, sh_depth_cap, sh_color_len, sh_depth_len;
    int sh_valid;
    unsigned long long pend[2];     /* wie g_pend_id */
} HwTgt;
#define HW_TGT_N 4
static HwTgt g_tgt[HW_TGT_N];
static unsigned long long g_tgt_clock;
static int g_tgt_reused;                    /* letztes create_targets ohne Laden */
static unsigned long long g_tgt_kept;       /* Diagnose: Wechsel ohne Laden */

static void tgt_release(HwTgt *t)
{
#define TREL(p, T) if (t->p) { T##_Release(t->p); t->p = NULL; }
    TREL(color_srv, ID3D11ShaderResourceView);
    TREL(depth_srv, ID3D11ShaderResourceView);
    TREL(stencil_srv, ID3D11ShaderResourceView);
    TREL(color_stage, ID3D11Texture2D);
    TREL(color_shadow_srv, ID3D11ShaderResourceView);
    TREL(color_shadow, ID3D11Texture2D);
    TREL(color_rtv, ID3D11RenderTargetView);
    TREL(color_tex, ID3D11Texture2D);
    TREL(depth_stage, ID3D11Texture2D);
    TREL(dsv, ID3D11DepthStencilView);
    TREL(depth_tex, ID3D11Texture2D);
#undef TREL
    free(t->sh_color);
    free(t->sh_depth);
    memset(t, 0, sizeof(*t));
}

static void tgt_release_all(void)
{
    int i;
    for (i = 0; i < HW_TGT_N; i++) tgt_release(&g_tgt[i]);
}

/* Aktuelles Ziel (Globale) in einen Cache-Platz legen. */
static void tgt_park(void)
{
    HwTgt *t = NULL;
    int i;
    if (g_color_tex == NULL || g_target_w <= 0) {
        release_targets();
        return;
    }
    for (i = 0; i < HW_TGT_N; i++)
        if (!g_tgt[i].used) { t = &g_tgt[i]; break; }
    if (t == NULL) {
        t = &g_tgt[0];
        for (i = 1; i < HW_TGT_N; i++)
            if (g_tgt[i].last_use < t->last_use) t = &g_tgt[i];
        tgt_release(t);
    }
    t->used = 1;
    t->st = g_state;
    t->scale = g_scale;
    t->content_ok = g_sh_valid && !g_rendered && !g_guest_dirty &&
                    g_state.color_format == 0u && g_state.color_mem != NULL &&
                    g_state.depth_mem != NULL && g_sh_color_len != 0u && g_sh_depth_len != 0u;
    t->last_use = ++g_tgt_clock;
    t->color_tex = g_color_tex; t->color_rtv = g_color_rtv; t->color_srv = g_color_srv;
    t->color_shadow = g_color_shadow; t->color_shadow_srv = g_color_shadow_srv;
    t->color_stage = g_color_stage;
    t->depth_tex = g_depth_dsv_tex; t->dsv = g_dsv; t->depth_srv = g_depth_srv;
    t->stencil_srv = g_stencil_srv; t->depth_stage = g_depth_stage;
    t->sh_color = g_sh_color; t->sh_depth = g_sh_depth;
    t->sh_color_cap = g_sh_color_cap; t->sh_depth_cap = g_sh_depth_cap;
    t->sh_color_len = g_sh_color_len; t->sh_depth_len = g_sh_depth_len;
    t->sh_valid = g_sh_valid;
    t->pend[0] = g_pend_id[0]; t->pend[1] = g_pend_id[1];
    g_pend_id[0] = g_pend_id[1] = 0;
    g_color_tex = NULL; g_color_rtv = NULL; g_color_srv = NULL;
    g_color_shadow = NULL; g_color_shadow_srv = NULL; g_color_stage = NULL;
    g_depth_dsv_tex = NULL; g_dsv = NULL; g_depth_srv = NULL; g_stencil_srv = NULL;
    g_depth_stage = NULL;
    g_sh_color = NULL; g_sh_depth = NULL;
    g_sh_color_cap = g_sh_depth_cap = 0;
    shadow_invalidate();
    g_cur_surf = NULL;
    g_target_w = g_target_h = 0;
}

/* Cache-Platz fuer st in die Globalen holen; Rueckgabe 1 = ohne Laden
 * weiterrendern (Gastbytes unveraendert seit dem Rueckschreiben). */
static int tgt_take(const HwDrawState *st, int *found)
{
    HwTgt *t = NULL;
    int i, same;
    *found = 0;
    for (i = 0; i < HW_TGT_N; i++)
        if (g_tgt[i].used && g_tgt[i].scale == g_scale && same_target(&g_tgt[i].st, st)) {
            t = &g_tgt[i];
            break;
        }
    if (t == NULL) return 0;
    *found = 1;
    /* Ein noch nicht zurueckgelesener Teil (HwPub lebt) ist geschuetzt und
       damit unveraendert; nur die uebrigen Teile per Schattenkopie pruefen. */
    if (t->content_ok && t->sh_valid) {
        if (!pub_live(t->pend[0])) pub_access_l(st->color_mem, t->sh_color_len, 0, "ziel_pruefen");
        if (!pub_live(t->pend[1])) pub_access_l(st->depth_mem, t->sh_depth_len, 0, "ziel_pruefen");
    }
    same = t->content_ok && t->sh_valid &&
           (pub_live(t->pend[0]) ||
            memcmp(gv(st->color_mem), t->sh_color, t->sh_color_len) == 0) &&
           (pub_live(t->pend[1]) ||
            memcmp(gv(st->depth_mem), t->sh_depth, t->sh_depth_len) == 0);
    g_pend_id[0] = same ? t->pend[0] : 0;
    g_pend_id[1] = same ? t->pend[1] : 0;
    g_color_tex = t->color_tex; g_color_rtv = t->color_rtv; g_color_srv = t->color_srv;
    g_color_shadow = t->color_shadow; g_color_shadow_srv = t->color_shadow_srv;
    g_color_stage = t->color_stage;
    g_depth_dsv_tex = t->depth_tex; g_dsv = t->dsv; g_depth_srv = t->depth_srv;
    g_stencil_srv = t->stencil_srv; g_depth_stage = t->depth_stage;
    g_sh_color = t->sh_color; g_sh_depth = t->sh_depth;
    g_sh_color_cap = t->sh_color_cap; g_sh_depth_cap = t->sh_depth_cap;
    if (same) {
        g_sh_color_len = t->sh_color_len;
        g_sh_depth_len = t->sh_depth_len;
        g_sh_valid = 1;
    } else {
        shadow_invalidate();
    }
    memset(t, 0, sizeof(*t));       /* Ressourcen gehoeren jetzt den Globalen */
    return same;
}

/* Laden per Clear (Arbeitspaket 12): Das Spiel loescht seine Ziele je
 * Halbbild per MemoryFill; beim Neuladen bestehen die Gastbytes dann aus
 * einem einzigen Element. Statt zu dekodieren und hochzuladen (Tiefe ueber
 * die Staging-Textur: Map(WRITE) wartete, bis die GPU deren letzte Kopie
 * ausgefuehrt hatte, ~8 ms je Laden in der Schiesspassage) wird das Ziel auf
 * den Wert dieses Elements geloescht. Gleich wie das Laden: jedes Pixel
 * bekaeme denselben dekodierten Wert. Bedingungen: Breite/Hoehe Vielfache
 * von 8 (sonst lesen die Ladeschleifen ueber w*h Elemente hinaus), der
 * ganze Puffer liegt im
 * Gastbereich (sonst blieben Pixel beim Laden auf dem Vorgabewert), die
 * Bytes sind periodisch mit der Elementgroesse, und der Clear-Wert wird
 * exakt zur Ganzzahl (UNORM8: v/255; D16: z/65535; D24 als D32_FLOAT:
 * z/2^24 exakt; D24S8: z/(2^24-1) nur, wenn float den Wert mit Abstand
 * trifft, sonst Laden). */
static int uniform_bytes(const unsigned char *p, uint64_t n, uint32_t bpp)
{
    return p != NULL && n >= bpp && n % bpp == 0u &&
           memcmp(p, p + bpp, (size_t)(n - bpp)) == 0;
}

static int color_clear_value(const HwDrawState *st, int w, int h, float out[4])
{
    uint32_t bpp = fmt_bpp(st->color_format);
    uint64_t n = (uint64_t)w * (uint64_t)h * bpp;
    unsigned char px[4];
    int i;
    /* Ganze 8x8-Kacheln: dann liest die Ladeschleife genau diese n Bytes. */
    if ((w & 7) != 0 || (h & 7) != 0) return 0;
    if (st->color_mem == NULL || n > st->color_size) return 0;
    if (!uniform_bytes(gv(st->color_mem), n, bpp)) return 0;
    if (st->color_format == 0u) {
        const unsigned char *m = gv(st->color_mem);   /* Gast A,B,G,R */
        px[0] = m[3]; px[1] = m[2]; px[2] = m[1]; px[3] = m[0];
    } else {
        color_decode(gv(st->color_mem), st->color_format, px);
    }
    for (i = 0; i < 4; i++) out[i] = (float)px[i] / 255.0f;
    return 1;
}

static int depth_clear_value(const HwDrawState *st, int w, int h, float *z_out,
                             unsigned char *s_out)
{
    uint32_t bpp = depth_bpp(st->depth_format);
    uint64_t n = (uint64_t)w * (uint64_t)h * bpp;
    const unsigned char *m;
    uint32_t z, s = 0;
    if ((w & 7) != 0 || (h & 7) != 0) return 0;      /* wie color_clear_value */
    if (st->depth_mem == NULL || n > st->depth_size) return 0;
    m = gv(st->depth_mem);
    if (!uniform_bytes(m, n, bpp)) return 0;
    z = (uint32_t)m[0] | ((uint32_t)m[1] << 8);
    if (st->depth_format != 0u) z |= (uint32_t)m[2] << 16;
    if (st->depth_format == 3u) s = m[3];
    if (st->depth_format == 0u) {
        *z_out = (float)z / 65535.0f;
    } else if (st->depth_format == 3u) {
        float f = (float)z / 16777215.0f;
        double e = (double)f * 16777215.0 - (double)z;
        if (e > 0.25 || e < -0.25) return 0;
        *z_out = f;
    } else {
        *z_out = (float)z / 16777216.0f;      /* wie depth_from_guest */
    }
    *s_out = (unsigned char)s;
    return 1;
}

static int create_targets(const HwDrawState *st) {
    D3D11_TEXTURE2D_DESC td;
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd;
    D3D11_MAPPED_SUBRESOURCE map;
    int w = (int)st->color_width, h = (int)st->color_height;
    unsigned char *stage;
    uint32_t bpp = fmt_bpp(st->color_format);
    int x, y, found = 0, keep, cleared = 0;
    DXGI_FORMAT dfmt = depth_dxgi(st->depth_format);
    HwDrawState sv;                 /* st mit Zweitansicht (Laden) */
    const HwDrawState *st0 = st;    /* Gastzeiger (Hauptansicht) */

    g_tgt_reused = 0;
    tgt_park();
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return 0;
    keep = tgt_take(st, &found);
    if (found) goto upload;

    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    /* M17: bei interner Aufloesung > 1 wird das native Ziel nach dem Laden
       vergroessert (surf_attach) und braucht dafuer eine SRV. */
    if (g_scale > 1) td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_color_tex))) return 0;
    memset(&rd, 0, sizeof(rd));
    rd.Format = td.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)g_color_tex,
                                                   &rd, &g_color_rtv))) return 0;
    if (g_scale > 1 && FAILED(ID3D11Device_CreateShaderResourceView(
            g_dev, (ID3D11Resource *)g_color_tex, NULL, &g_color_srv))) return 0;

    /* Schattenkopie des Farbziels fuer LogicOp und Shader-Blending. */
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_color_shadow))) return 0;
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv;
        memset(&sv, 0, sizeof(sv));
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        if (FAILED(ID3D11Device_CreateShaderResourceView(
                g_dev, (ID3D11Resource *)g_color_shadow, &sv, &g_color_shadow_srv)))
            return 0;
    }

    /* Tiefen-/Stencilziel im Gastformat (D16/D24/D24S8) plus Staging fuer
       Laden und Rueckschreiben. */
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = dfmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (g_scale > 1) {
        /* typenlos, damit surf_upscale_depth Tiefe/Stencil lesen kann */
        td.Format = (st->depth_format == 0u) ? DXGI_FORMAT_R16_TYPELESS :
                    (st->depth_format == 3u) ? DXGI_FORMAT_R24G8_TYPELESS :
                                               DXGI_FORMAT_R32_TYPELESS;
        td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    }
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_depth_dsv_tex))) return 0;
    td.Format = dfmt;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (g_scale > 1) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv;
        memset(&sv, 0, sizeof(sv));
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        sv.Format = (st->depth_format == 0u) ? DXGI_FORMAT_R16_UNORM :
                    (st->depth_format == 3u) ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS :
                                               DXGI_FORMAT_R32_FLOAT;
        if (FAILED(ID3D11Device_CreateShaderResourceView(
                g_dev, (ID3D11Resource *)g_depth_dsv_tex, &sv, &g_depth_srv))) return 0;
        if (st->depth_format == 3u) {
            sv.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
            if (FAILED(ID3D11Device_CreateShaderResourceView(
                    g_dev, (ID3D11Resource *)g_depth_dsv_tex, &sv, &g_stencil_srv))) return 0;
        }
    }
    memset(&dd, 0, sizeof(dd));
    dd.Format = dfmt;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    if (FAILED(ID3D11Device_CreateDepthStencilView(g_dev, (ID3D11Resource *)g_depth_dsv_tex,
                                                    &dd, &g_dsv))) return 0;

    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_depth_stage))) return 0;

    /* Staging-Textur fuer den Farb-Rueckweg. */
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_color_stage))) return 0;

upload:
    if (keep) {
        g_tgt_kept++;
    } else {
        /* Neu laden liest die Gastbytes: ausstehende Ergebnisse in diesem
           Bereich (auch des Ziels selbst) zuerst in den Gast. */
        g_pend_id[0] = g_pend_id[1] = 0;
        if (st->color_mem)
            pub_access_l(st->color_mem, (uint64_t)w * h * bpp, 0, "ziel_laden");
        if (st->depth_mem)
            pub_access_l(st->depth_mem, (uint64_t)w * h * depth_bpp(st->depth_format), 0,
                         "ziel_laden");
        {
            float cc[4], cz;
            unsigned char cs;
            if (color_clear_value(st, w, h, cc)) {
                ID3D11DeviceContext_ClearRenderTargetView(g_ctx, g_color_rtv, cc);
                cleared |= 1;
                g_tgt_clears++;
            }
            if (depth_clear_value(st, w, h, &cz, &cs)) {
                UINT fl = D3D11_CLEAR_DEPTH;
                if (st->depth_format == 3u) fl |= D3D11_CLEAR_STENCIL;
                ID3D11DeviceContext_ClearDepthStencilView(g_ctx, g_dsv, fl, cz, cs);
                cleared |= 2;
                g_tgt_clears++;
            }
        }
        sv = *st;
        sv.color_mem = gv(st->color_mem);
        sv.depth_mem = gv(st->depth_mem);
        st = &sv;
        /* Gastinhalt in eine lineare RGBA8-Flaeche dekodieren (PICA-Kachelung). */
        stage = (cleared & 1) ? NULL : (unsigned char *)calloc((size_t)w * h * 4u, 1);
        if (!stage && !(cleared & 1)) return 0;
        if (cleared & 1) {
            /* per Clear geladen */
        } else if (st->color_format == 0u && tile_fast_ok(st->color_mem, w, h, 4u, st->color_size)) {
            /* RGBA8 (Gast A,B,G,R): Byte-Tausch wie color_decode Format 0 */
            for (y = 0; y < h; y++) {
                uint32_t yp = (uint32_t)h - 1u - (uint32_t)y;
                const unsigned char *src = st->color_mem + tile_row_off(yp, (uint32_t)w, 4u);
                uint32_t *row = (uint32_t *)(stage + (size_t)y * (size_t)w * 4u);
                int tx, k;
                for (tx = 0; tx < w; tx += 8) {
                    const unsigned char *tile = src + (size_t)tx * 32u;
                    for (k = 0; k < 8; k++) {
                        uint32_t v;
                        memcpy(&v, tile + tile_xlut[k] * 4u, 4);
                        row[tx + k] = (v >> 24) | ((v >> 8) & 0xFF00u) |
                                      ((v << 8) & 0xFF0000u) | (v << 24);
                    }
                }
            }
        } else if (st->color_mem != NULL) {
            for (y = 0; y < h; y++) {
                uint32_t yp = (uint32_t)h - 1u - (uint32_t)y;
                unsigned char *row = stage + (size_t)y * (size_t)w * 4u;
                for (x = 0; x < w; x++) {
                    uint32_t off = p_morton_offset((uint32_t)x, yp, bpp) +
                                   (yp & ~7u) * (uint32_t)w * bpp;
                    unsigned char px[4];
                    if ((size_t)off + bpp > st->color_size) continue;
                    color_decode(st->color_mem + off, st->color_format, px);
                    memcpy(row + x * 4, px, 4);
                }
            }
        }
        if (stage) {
            ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_color_tex, 0, NULL,
                                                  stage, (UINT)w * 4u, 0);
            free(stage);
        }
        if (!(cleared & 2)) {
            if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_depth_stage, 0,
                                               D3D11_MAP_WRITE, 0, &map))) return 0;
            depth_from_guest(st, (unsigned char *)map.pData, map.RowPitch, w, h);
            ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_depth_stage, 0);
            ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_depth_dsv_tex,
                                             (ID3D11Resource *)g_depth_stage);
        }
        g_target_loads++;
    }
    g_tgt_reused = keep;
    g_target_w = w;
    g_target_h = h;
    g_dirty_y0 = 0x7FFFFFFF;
    g_dirty_y1 = -1;
    g_guest_dirty = 0;
    g_rendered = 0;
    g_depth_dirty = 0;
    surf_attach(st0);
    return 1;
}

/* Eckpunkt-Shader mit fertiger Tiefe; ohne sie bleibt nur SV_Depth. */
static void fz_init(const D3D11_RASTERIZER_DESC *base)
{
    static const D3D_SHADER_MACRO defs[2][3] = {
        { { "HW_FIXZ", "1" }, { NULL, NULL }, { NULL, NULL } },
        { { "HW_FIXZ", "1" }, { "HW_MIDVS", "1" }, { NULL, NULL } } };
    D3D11_RASTERIZER_DESC rd = *base;
    D3D11_BUFFER_DESC bd;
    int i;
    g_fz_ok = 1;
    for (i = 0; i < 2; i++) {
        ID3DBlob *b = NULL, *err = NULL;
        if (FAILED(g_pfn_d3d_compile(k_hlsl, strlen(k_hlsl), "pica_hw_fz", defs[i], NULL,
                                     i ? "VSMid" : "VSMain", "vs_5_0", 0, 0, &b, &err)) ||
            FAILED(ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b),
                                                   ID3D10Blob_GetBufferSize(b), NULL, &g_vs_fz[i]))) {
            g_fz_ok = 0;
            if (err) fprintf(stderr, "[hw] VS FIXZ: %s\n", (char *)ID3D10Blob_GetBufferPointer(err));
        }
        if (b) ID3D10Blob_Release(b);
        if (err) ID3D10Blob_Release(err);
    }
    rd.DepthClipEnable = FALSE;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_fz_v[0] = g_fz_v[1] = 1e30f;
    if (FAILED(ID3D11Device_CreateRasterizerState(g_dev, &rd, &g_rs_fz)) ||
        FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_fz_cb))) g_fz_ok = 0;
}

static int init_pipeline(void) {
    D3D11_INPUT_ELEMENT_DESC elems[7];
    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    D3D11_BUFFER_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    D3D11_DEPTH_STENCIL_DESC ds;
    D3D11_BLEND_DESC bl;
    D3D11_TEXTURE2D_DESC td;
    D3D11_SUBRESOURCE_DATA sd;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv;
    unsigned char white[4] = {255, 255, 255, 255};
    ID3D11Texture2D *dummy = NULL;
    HRESULT hr;

    hr = g_pfn_d3d_compile(k_hlsl, strlen(k_hlsl), "pica_hw", NULL, NULL, "VSMain",
                    "vs_5_0", 0, 0, &vsb, &err);
    if (FAILED(hr)) {
        if (err) { fprintf(stderr, "[hw] VS-Fehler: %s\n", (char *)ID3D10Blob_GetBufferPointer(err)); }
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    hr = g_pfn_d3d_compile(k_hlsl, strlen(k_hlsl), "pica_hw", NULL, NULL, "PSMain",
                    "ps_5_0", 0, 0, &psb, &err);
    if (FAILED(hr)) {
        if (err) { fprintf(stderr, "[hw] PS-Fehler: %s\n", (char *)ID3D10Blob_GetBufferPointer(err)); }
        if (err) ID3D10Blob_Release(err);
        ID3D10Blob_Release(vsb);
        return 0;
    }
    memset(elems, 0, sizeof(elems));
    elems[0].SemanticName = "POSITION"; elems[0].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    elems[1].SemanticName = "COLOR"; elems[1].SemanticIndex = 0;
    elems[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    elems[1].AlignedByteOffset = 16;
    elems[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    elems[2].SemanticName = "TEXCOORD"; elems[2].SemanticIndex = 0;
    elems[2].Format = DXGI_FORMAT_R32G32_FLOAT;
    elems[2].AlignedByteOffset = 32;
    elems[3].SemanticName = "TEXCOORD"; elems[3].SemanticIndex = 1;
    elems[3].Format = DXGI_FORMAT_R32G32_FLOAT;
    elems[3].AlignedByteOffset = 40;
    elems[4].SemanticName = "TEXCOORD"; elems[4].SemanticIndex = 2;
    elems[4].Format = DXGI_FORMAT_R32G32_FLOAT;
    elems[4].AlignedByteOffset = 48;
    elems[5].SemanticName = "TEXCOORD"; elems[5].SemanticIndex = 3;
    elems[5].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    elems[5].AlignedByteOffset = 56;           /* quat */
    elems[6].SemanticName = "TEXCOORD"; elems[6].SemanticIndex = 4;
    elems[6].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    elems[6].AlignedByteOffset = 72;           /* view.xyz, tc0_w */
    elems[2].InputSlotClass = elems[3].InputSlotClass = elems[4].InputSlotClass =
        elems[5].InputSlotClass = elems[6].InputSlotClass =
        D3D11_INPUT_PER_VERTEX_DATA;
    if (FAILED(ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vsb),
                                               ID3D10Blob_GetBufferSize(vsb), NULL, &g_vs))) {
        ID3D10Blob_Release(vsb); ID3D10Blob_Release(psb); return 0;
    }
    if (FAILED(ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(psb),
                                              ID3D10Blob_GetBufferSize(psb), NULL, &g_ps))) {
        ID3D10Blob_Release(vsb); ID3D10Blob_Release(psb); return 0;
    }
    if (FAILED(ID3D11Device_CreateInputLayout(g_dev, elems, 7,
                                              ID3D10Blob_GetBufferPointer(vsb),
                                              ID3D10Blob_GetBufferSize(vsb), &g_layout))) {
        ID3D10Blob_Release(vsb); ID3D10Blob_Release(psb); return 0;
    }
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);
    {
        static const D3D_SHADER_MACRO defs[2] = { { "HW_MIDVS", "1" }, { NULL, NULL } };
        D3D11_INPUT_ELEMENT_DESC em[9];
        memcpy(em, elems, 7 * sizeof(em[0]));
        em[7] = em[8] = em[6];
        em[7].SemanticIndex = 5;
        em[7].AlignedByteOffset = 88;           /* prev */
        em[8].SemanticIndex = 6;
        em[8].AlignedByteOffset = 104;          /* puv */
        vsb = NULL;
        err = NULL;
        hr = g_pfn_d3d_compile(k_hlsl, strlen(k_hlsl), "pica_hw_mid", defs, NULL, "VSMid",
                               "vs_5_0", 0, 0, &vsb, &err);
        if (SUCCEEDED(hr) &&
            SUCCEEDED(ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vsb),
                                                      ID3D10Blob_GetBufferSize(vsb), NULL,
                                                      &g_vs_mid)))
            ID3D11Device_CreateInputLayout(g_dev, em, 9, ID3D10Blob_GetBufferPointer(vsb),
                                           ID3D10Blob_GetBufferSize(vsb), &g_layout_mid);
        else if (err)
            fprintf(stderr, "[hw] VSMid: %s\n", (char *)ID3D10Blob_GetBufferPointer(err));
        if (vsb) ID3D10Blob_Release(vsb);
        if (err) ID3D10Blob_Release(err);
    }

    /* TEV-Constant-Buffer: 176 Woerter + k_om/k_blend/k_fog + Fog-LUT
       (128 x uint4) = 700 Woerter. */
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = 700u * 4u;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_cb))) return 0;

    /* Dynamischer Vertex-Ringpuffer fuer die gebuendelten Dreiecke. */
    {
        D3D11_BUFFER_DESC vd;
        memset(&vd, 0, sizeof(vd));
        vd.ByteWidth = (UINT)(sizeof(HwVertex) * (size_t)HW_VB_CAP);
        vd.Usage = D3D11_USAGE_DYNAMIC;
        vd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &vd, NULL, &g_vb))) return 0;
        g_vb_pos = 0;
    }

    /* Lighting-Constant-Buffer (LightCB, b1) */
    bd.ByteWidth = (UINT)sizeof(LightCbData);
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_lcb))) return 0;

    /* Lighting-LUTs: 24 x 256 float2 (Wert, Differenz) */
    {
        D3D11_BUFFER_DESC lb;
        D3D11_SHADER_RESOURCE_VIEW_DESC lv;
        memset(&lb, 0, sizeof(lb));
        lb.ByteWidth = (UINT)sizeof(g_lut_cpu);
        lb.Usage = D3D11_USAGE_DEFAULT;
        lb.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &lb, NULL, &g_lut_buf))) return 0;
        memset(&lv, 0, sizeof(lv));
        lv.Format = DXGI_FORMAT_R32G32_FLOAT;
        lv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        lv.Buffer.FirstElement = 0;
        lv.Buffer.NumElements = 24u * 256u;
        if (FAILED(ID3D11Device_CreateShaderResourceView(
                g_dev, (ID3D11Resource *)g_lut_buf, &lv, &g_lut_srv)))
            return 0;
        g_lut_valid = 0;
    }

    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    if (FAILED(ID3D11Device_CreateRasterizerState(g_dev, &rd, &g_rs))) return 0;
    fz_init(&rd);

    memset(&ds, 0, sizeof(ds));
    ds.DepthEnable = FALSE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &ds, &g_dss))) return 0;

    memset(&bl, 0, sizeof(bl));
    bl.RenderTarget[0].BlendEnable = FALSE;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    bl.RenderTarget[1].BlendEnable = FALSE;
    bl.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bl, &g_bs))) return 0;

    /* 1x1-Platzhaltertextur, damit Load() auf unbenutzten Einheiten gueltig ist. */
    memset(&td, 0, sizeof(td));
    td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    memset(&sd, 0, sizeof(sd));
    sd.pSysMem = white;
    sd.SysMemPitch = 4;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, &sd, &dummy))) return 0;
    memset(&sv, 0, sizeof(sv));
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)dummy,
                                                     &sv, &g_tex_dummy))) {
        ID3D11Texture2D_Release(dummy);
        return 0;
    }
    ID3D11Texture2D_Release(dummy);
    /* M17: Hilfspipeline (Vergroessern, GPU-DisplayTransfer). Ohne sie
       laeuft der Renderer wie bisher (Anzeige ueber das CPU-Bild). */
    if (!util_init()) {
        printf("[hw] Hilfspipeline nicht verfuegbar, interne Aufloesung 1\n");
        util_release();
        g_scale = 1;
    }
    return 1;
}

/* <exe-Ordner>\shadercache, wird angelegt. */
static void shadercache_dir(char *out, size_t n)
{
    char exe[MAX_PATH], *slash;
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (len == 0 || len >= sizeof(exe) || (slash = strrchr(exe, '\\')) == NULL) snprintf(exe, sizeof(exe), ".");
    else *slash = '\0';
    snprintf(out, n, "%s\\shadercache", exe);
    CreateDirectoryA(out, NULL);
}

int hw_init(const char *driver) {
    D3D11_FEATURE_DATA_THREADING dummy;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr;
    (void)dummy;
    if (InterlockedCompareExchange(&g_hw_cs_init, 2, 0) == 0) {
        InitializeCriticalSection(&g_hw_cs);
        g_hw_cs_init = 1;
    }
    if (g_ready) return 1;
    if (driver != NULL && strcmp(driver, "vulkan") == 0) {
        char dir[MAX_PATH + 16];
        shadercache_dir(dir, sizeof(dir));
        if (!vkd_create(&g_dev, &g_ctx, dir)) {
            printf("[hw] Vulkan nicht verfuegbar\n");
            return 0;
        }
        g_warp = 0;
        g_pfn_d3d_compile = vkd_compile;
        if (!init_pipeline()) {
            hw_shutdown();
            return 0;
        }
        g_ready = 1;
        printf("[hw] Vulkan aktiv (%s)\n", vkd_name());
        return 1;
    }
    if (!hw_load_dlls()) {
        fprintf(stderr, "[hw] D3D11 nicht ladbar, Software-Pfad bleibt aktiv\n");
        return 0;
    }
    g_warp = (driver != NULL && strcmp(driver, "warp") == 0);
    hr = g_pfn_d3d11_create(NULL, g_warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE,
                           NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
    if (FAILED(hr) && !g_warp) {
        printf("[hw] Hardware-Treiber nicht verfuegbar (hr=%08lX), Fallback WARP\n",
               (unsigned long)hr);
        g_warp = 1;
        hr = g_pfn_d3d11_create(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0,
                               D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[hw] D3D11-Device fehlgeschlagen (hr=%08lX)\n", (unsigned long)hr);
        return 0;
    }
    if (!init_pipeline()) {
        hw_shutdown();
        return 0;
    }
    g_ready = 1;
    printf("[hw] D3D11 aktiv (%s, feature level 0x%X)\n", hw_driver_name(), (unsigned)fl);
    return 1;
}

static void hb_release(void);
void hw_shutdown(void) {
    int i;
    for (i = 0; i < HW_TEX_CACHE_N; i++) {
        if (g_texcache[i].srv) { ID3D11ShaderResourceView_Release(g_texcache[i].srv); g_texcache[i].srv = NULL; }
        if (g_texcache[i].tex) { ID3D11Texture2D_Release(g_texcache[i].tex); g_texcache[i].tex = NULL; }
        memset(&g_texcache[i], 0, sizeof(g_texcache[i]));
        g_texkey[i] = 0u;
    }
    g_tex_cache_bytes = 0;
    g_texbind[0] = g_texbind[1] = g_texbind[2] = -1;
    pub_release_all();
    pool_release_all();
    ov_release();
    if (g_tex_dummy) { ID3D11ShaderResourceView_Release(g_tex_dummy); g_tex_dummy = NULL; }
    release_targets();
    tgt_release_all();
    surf_release_all();
    util_release();
    spec_release();
    filt_release();
    if (g_bs) { ID3D11BlendState_Release(g_bs); g_bs = NULL; }
    if (g_dss) { ID3D11DepthStencilState_Release(g_dss); g_dss = NULL; }
    if (g_rs) { ID3D11RasterizerState_Release(g_rs); g_rs = NULL; }
    if (g_rs_fz) { ID3D11RasterizerState_Release(g_rs_fz); g_rs_fz = NULL; }
    if (g_fz_cb) { ID3D11Buffer_Release(g_fz_cb); g_fz_cb = NULL; }
    for (i = 0; i < 2; i++)
        if (g_vs_fz[i]) { ID3D11VertexShader_Release(g_vs_fz[i]); g_vs_fz[i] = NULL; }
    hb_release();
    if (g_cb) { ID3D11Buffer_Release(g_cb); g_cb = NULL; }
    if (g_lcb) { ID3D11Buffer_Release(g_lcb); g_lcb = NULL; }
    if (g_vb) { ID3D11Buffer_Release(g_vb); g_vb = NULL; }
    free(g_cov); g_cov = NULL; g_cov_w = g_cov_h = 0;
    free(g_lay); g_lay = NULL;
    g_pend_n = 0;
    g_lay_n = 0;
    g_batch_ok = 0;
    if (g_lut_srv) { ID3D11ShaderResourceView_Release(g_lut_srv); g_lut_srv = NULL; }
    if (g_lut_buf) { ID3D11Buffer_Release(g_lut_buf); g_lut_buf = NULL; }
    g_lut_valid = 0;
    g_lcb_valid = 0;
    if (g_layout) { ID3D11InputLayout_Release(g_layout); g_layout = NULL; }
    if (g_layout_mid) { ID3D11InputLayout_Release(g_layout_mid); g_layout_mid = NULL; }
    if (g_vs_mid) { ID3D11VertexShader_Release(g_vs_mid); g_vs_mid = NULL; }
    {
        int m;
        for (m = 0; m < HW_INTERP_MAX; m++)
            if (g_mid_cb[m]) { ID3D11Buffer_Release(g_mid_cb[m]); g_mid_cb[m] = NULL; }
        g_mid_cb_n = -1;
    }
    if (g_ps) { ID3D11PixelShader_Release(g_ps); g_ps = NULL; }
    if (g_vs) { ID3D11VertexShader_Release(g_vs); g_vs = NULL; }
    if (g_ctx) { ID3D11DeviceContext_Release(g_ctx); g_ctx = NULL; }
    if (g_dev) { ID3D11Device_Release(g_dev); g_dev = NULL; }
    g_ready = 0;
    g_have_state = 0;
    g_guest_dirty = 1;
    g_rendered = 0;
    g_depth_dirty = 0;
    free(g_sh_color); g_sh_color = NULL;
    free(g_sh_depth); g_sh_depth = NULL;
    g_sh_color_cap = g_sh_depth_cap = 0;
    shadow_invalidate();
    g_sync_kept = g_sync_reloads = 0;
    g_target_loads = 0;
    hw_release_dlls();
}

/* ---- Constant Buffer ---------------------------------------------------
 * Layout exakt wie cbuffer PicaCB in k_hlsl (700 Woerter / 2800 Byte). */
typedef union {
    float f[700];
    uint32_t u[700];
} CbData;

/* LUT-Zeilen nur bei geaenderter Generation pruefen und nur geaenderte
 * Zeilen (2 KB) hochladen: der Titel laedt LUTs oft je Material neu. */
static void light_upload_luts(const HwLighting *hl)
{
    static float row[256][2];
    uint32_t l, i;
    if (hl->lut_val == NULL || hl->lut_diff == NULL) return;
    if (g_lut_valid && hl->lut_gen == g_lut_gen_seen) return;
    for (l = 0; l < 24u; l++) {
        /* Nur LUTs mit neuen Schreibzugriffen pruefen (der Titel laedt
           LUTs je Material neu, meist mit demselben Inhalt). */
        if (g_lut_valid && hl->lut_rowgen != NULL &&
            hl->lut_rowgen[l] == g_lut_rowgen_seen[l])
            continue;
        if (hl->lut_rowgen != NULL) g_lut_rowgen_seen[l] = hl->lut_rowgen[l];
        for (i = 0; i < 256u; i++) {
            row[i][0] = hl->lut_val[l * 256u + i];
            row[i][1] = hl->lut_diff[l * 256u + i];
        }
        if (!g_lut_valid || memcmp(row, g_lut_cpu[l], sizeof(row)) != 0) {
            D3D11_BOX box;
            memcpy(g_lut_cpu[l], row, sizeof(row));
            box.left = (UINT)(l * sizeof(row));
            box.right = (UINT)((l + 1u) * sizeof(row));
            box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
            ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_lut_buf,
                                                  0, &box, row, 0, 0);
        }
    }
    g_lut_valid = 1;
    g_lut_gen_seen = hl->lut_gen;
}

static void set_light_constants(const HwDrawState *st)
{
    LightCbData cb;
    D3D11_MAPPED_SUBRESOURCE map;
    const HwLighting *hl = &st->light;
    uint32_t i;

    memset(&cb, 0, sizeof(cb));
    if (hl->enabled) {
        light_upload_luts(hl);
        cb.cfg[0] = hl->config0;
        cb.cfg[1] = hl->config1;
        cb.cfg[2] = hl->config;
        cb.cfg[3] = hl->nlights > 8u ? 8u : hl->nlights;
        cb.gal[0] = hl->gal[0]; cb.gal[1] = hl->gal[1]; cb.gal[2] = hl->gal[2];
        cb.in[0] = hl->inputs;
        cb.in[1] = hl->abs_bits;
        for (i = 0; i < 7u; i++) cb.scl[i] = hl->scale[i];
        for (i = 0; i < cb.cfg[3]; i++) {
            const HwLight *h = &hl->light[i];
            memcpy(cb.pos[i], h->position, 3 * sizeof(float));
            memcpy(cb.spot[i], h->spot_dir, 3 * sizeof(float));
            memcpy(cb.spec0[i], h->spec0, 3 * sizeof(float));
            memcpy(cb.spec1[i], h->spec1, 3 * sizeof(float));
            memcpy(cb.diff[i], h->diffuse, 3 * sizeof(float));
            memcpy(cb.amb[i], h->ambient, 3 * sizeof(float));
            cb.dist[i][0] = h->dist_scale;
            cb.dist[i][1] = h->dist_bias;
            cb.flag[i][0] = h->lcfg;
            cb.flag[i][1] = h->num & 7u;
            cb.flag[i][2] = h->enables;
        }
    }
    if (!g_lcb_valid || memcmp(&cb, &g_lcb_last, sizeof(cb)) != 0) {
        if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_lcb, 0,
                                           D3D11_MAP_WRITE_DISCARD, 0, &map)))
            return;
        memcpy(map.pData, &cb, sizeof(cb));
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_lcb, 0);
        g_lcb_last = cb;
        g_lcb_valid = 1;
    }
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 1, 1, &g_lcb);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 4, 1, &g_lut_srv);
}

/* Shader-Blending ist noetig, wenn D3D die PICA-Semantik nicht nativ
 * abbildet:
 *  - Min/Max werten die Faktoren nicht aus,
 *  - jeder Faktor ausser Zero/One: die PICA (Azahar sw_framebuffer.cpp
 *    EvaluateBlendEquation, p_blend_eq) rechnet ganzzahlig
 *    (s*sf + d*df) / 255 und schneidet ab, das D3D-Festfunktions-Blending
 *    rechnet in Gleitkomma und rundet zum Naechsten. Je Blend-Ebene ergibt
 *    das bis zu +1 LSB, bei gestapelten Ebenen (Titel: Nebel-Ebenen)
 *    gemessen bis +5 (M9-Bildvergleich, docs/GAME_NOTES.md).
 * Konstantfarbe + Konstantalpha in einem Draw (verschiedene D3D-Blend-
 * Konstanten) faellt unter den zweiten Punkt. */
static int pica_shader_blend(const HwDrawState *st) {
    uint32_t f[4];
    int i;
    if (!st->blend_enable) return 0;
    if (st->blend_eq_rgb >= 3u || st->blend_eq_a >= 3u) return 1;
    f[0] = st->blend_src_rgb; f[1] = st->blend_dst_rgb;
    f[2] = st->blend_src_a; f[3] = st->blend_dst_a;
    for (i = 0; i < 4; i++)
        if ((f[i] & 0xFu) > 1u) return 1;       /* nicht Zero/One */
    return 0;
}

static int pica_logic_active(const HwDrawState *st) {
    return !st->blend_enable && (st->logic_op & 0xFu) != 3u;
}

/* Texturfilter: ist das Alpha der Textureinheit u Deckkraft? Nur wenn der
 * Draw mit dem Quellalpha mischt oder danach aussortiert und keine TEV-Stufe
 * es als Farboperanden (Maske) liest. Quellen/Operanden wie im TEV-Shader:
 * je 4 Bit, 3..5 = Textur 0..2, Operand 2/3 = (1 -) Alpha. */
static int tex_alpha_is_opacity(const HwDrawState *st, int u)
{
    uint32_t f = st->blend_src_rgb & 0xFu, g = st->blend_dst_rgb & 0xFu;
    int used = st->alpha_test && st->alpha_func != 1u, i, k;
    if (st->blend_enable && (f == 6u || f == 7u || g == 6u || g == 7u)) used = 1;
    if (!used) return 0;
    for (i = 0; i < 6; i++) {
        uint32_t op = st->tev_ops[i] & 0xFu;
        int n = op == 0u ? 1 : (op == 4u || op >= 8u) ? 3 : 2;
        for (k = 0; k < n; k++)
            if (((st->tev_src[i] >> (4 * k)) & 0xFu) == 3u + (uint32_t)u &&
                (((st->tev_mod[i] >> (4 * k)) & 0xFu) | 1u) == 3u)
                return 0;
    }
    return 1;
}

static void set_constants(const HwDrawState *st, const ID3D11ShaderResourceView *srv[3]) {
    D3D11_MAPPED_SUBRESOURCE map;
    CbData cb;
    int i;
    (void)srv;

    memset(&cb, 0, sizeof(cb));
    cb.f[4] = st->depth_range;
    cb.f[5] = st->depth_near;
    /* Tiefe wie p_depth_stencil_test: z = (uint)(depth * (2^bits - 1)).
       D16/D24S8 (UNORM) runden beim Schreiben auf genau diese Ganzzahl,
       D24 liegt als D32_FLOAT mit Skala 2^24 vor (depth_from_guest). */
    if (st->depth_format == 0u) {
        cb.f[6] = 65535.0f;
        cb.f[10] = 65535.0f;
    } else if (st->depth_format == 3u) {
        cb.f[6] = 16777215.0f;
        cb.f[10] = 16777215.0f;
    } else {
        cb.f[6] = 16777215.0f;
        cb.f[10] = 16777216.0f;
    }
    cb.f[7] = st->alpha_test ? 1.0f : 0.0f;
    cb.f[8] = (float)st->alpha_func;
    cb.f[9] = (float)st->alpha_ref / 255.0f;
    for (i = 0; i < 6; i++) {
        cb.u[12 + i * 4 + 0] = st->tev_src[i];
        cb.u[36 + i * 4 + 0] = st->tev_mod[i];
        cb.u[60 + i * 4 + 0] = st->tev_ops[i];
        cb.u[84 + i * 4 + 0] = st->tev_cst[i];
        cb.u[108 + i * 4 + 0] = st->tev_scl[i];
    }
    cb.u[132] = st->tev_buf_in;
    cb.u[133] = st->tev_buf_color;
    for (i = 0; i < 3; i++) {
        cb.u[136 + i * 4 + 0] = st->tex[i].width;
        cb.u[136 + i * 4 + 1] = st->tex[i].height;
        cb.u[136 + i * 4 + 2] = st->tex[i].wrap_s;
        cb.u[136 + i * 4 + 3] = st->tex[i].wrap_t;
        cb.u[148 + i * 4 + 0] = st->tex[i].border_rgba;
        cb.u[148 + i * 4 + 1] = st->tex[i].enabled ? 1u : 0u;
        cb.u[148 + i * 4 + 2] = st->tex[i].filter;
        cb.u[148 + i * 4 + 3] = st->tex[i].type;
        cb.u[160 + i * 4 + 0] = (g_texbind[i] >= 0) ? 1u : 0u;
        /* k_tex2[i].yz: nur die Texturfilter-Variante liest sie */
        cb.u[160 + i * 4 + 1] = st->tex[i].mag_linear ? 1u : 0u;
        cb.u[160 + i * 4 + 2] = (uint32_t)tex_alpha_is_opacity(st, i);
    }
    cb.u[176] = (uint32_t)pica_shader_blend(st);
    cb.u[177] = pica_logic_active(st) ? (st->logic_op & 0xFu) : 0u;
    cb.u[178] = st->blend_const;
    cb.u[180] = st->blend_eq_rgb & 7u;
    cb.u[181] = st->blend_eq_a & 7u;
    cb.u[182] = (st->blend_src_rgb & 0xFu) | ((st->blend_dst_rgb & 0xFu) << 8);
    cb.u[183] = (st->blend_src_a & 0xFu) | ((st->blend_dst_a & 0xFu) << 8);
    cb.u[184] = (uint32_t)(st->fog_mode & 7);
    cb.u[185] = (uint32_t)(st->fog_flip ? 1 : 0);
    cb.u[186] = st->fog_color;
    for (i = 0; i < 128; i++) cb.u[188 + i * 4] = st->fog_lut[i];
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return;
    memcpy(map.pData, &cb, sizeof(cb));
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_cb, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_cb);
}

/* ---- Textur-Upload / Cache -------------------------------------------- */
/* Inhaltshash der Texturbytes: vier unabhaengige 64-Bit-Spuren (Wort fuer
 * Wort multiplizieren + Xorshift), Rest byteweise FNV-1a. Rund 8x schneller
 * als reines FNV-1a; die Texturen werden je Kommandoliste und nach jedem
 * Rueckschreiben neu geprueft. */
static uint64_t fnv1a(const unsigned char *p, uint32_t n)
{
    const uint64_t m = 0xFF51AFD7ED558CCDULL;
    uint64_t h0 = 1469598103934665603ULL, h1 = 0x9E3779B97F4A7C15ULL;
    uint64_t h2 = 0xC2B2AE3D27D4EB4FULL, h3 = 0x165667B19E3779F9ULL;
    uint32_t i = 0;
    for (; i + 32u <= n; i += 32u) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8u, 8);
        memcpy(&w2, p + i + 16u, 8);
        memcpy(&w3, p + i + 24u, 8);
        h0 = (h0 ^ w0) * m; h0 ^= h0 >> 29;
        h1 = (h1 ^ w1) * m; h1 ^= h1 >> 29;
        h2 = (h2 ^ w2) * m; h2 ^= h2 >> 29;
        h3 = (h3 ^ w3) * m; h3 ^= h3 >> 29;
    }
    h0 ^= (h1 * 31u) ^ (h2 * 961u) ^ (h3 * 29791u) ^ (uint64_t)n;
    for (; i < n; i++) {
        h0 ^= (uint64_t)p[i];
        h0 *= 1099511628211ULL;
    }
    return h0;
}

/* Gibt die D3D-Ressourcen eines Cache-Eintrags frei. */
static void texslot_release(HwTexSlot *s)
{
    free(s->src);
    if (s->srv) { ID3D11ShaderResourceView_Release(s->srv); s->srv = NULL; }
    if (s->tex) {
        ID3D11Texture2D_Release(s->tex);
        s->tex = NULL;
        g_tex_cache_bytes -= (unsigned long long)s->w * s->h * 4u;
    }
    memset(s, 0, sizeof(*s));
    g_texkey[s - g_texcache] = 0u;
}

/* Dekodiert die Kachelzeilen [trow0, trow1) eines PICA-Texturbilds nach
 * RGBA8; out zeigt auf Pixelzeile trow0*8 eines Bildes der Breite w.
 * Kachelreihenfolge wie p_lookup_texel: ti = (y/8)*(w/8) + x/8, innerhalb
 * der Kachel dekodiert gpu_pica_decode_texel (alle Formate inkl. ETC1).
 * RGBA8 (Format 0, Gastbytes A,B,G,R) direkt: je Morton-Index ein
 * Byte-Tausch, bitgleich zu gpu_pica_decode_texel (Selbsttest). */
void hw_tex_decode_rows(const unsigned char *src, uint32_t fmt, uint32_t w,
                        uint32_t trow0, uint32_t trow1, unsigned char *out)
{
    uint32_t ts = gpu_pica_tex_tile_size(fmt);
    uint32_t tw = w / 8u, tx, ty, k;
    if (fmt == 0u) {
        /* Morton-Index -> (x, y) innerhalb der 8x8-Kachel */
        static const uint8_t mx[64] = {
            0,1,0,1,2,3,2,3, 0,1,0,1,2,3,2,3, 4,5,4,5,6,7,6,7, 4,5,4,5,6,7,6,7,
            0,1,0,1,2,3,2,3, 0,1,0,1,2,3,2,3, 4,5,4,5,6,7,6,7, 4,5,4,5,6,7,6,7 };
        static const uint8_t my[64] = {
            0,0,1,1,0,0,1,1, 2,2,3,3,2,2,3,3, 0,0,1,1,0,0,1,1, 2,2,3,3,2,2,3,3,
            4,4,5,5,4,4,5,5, 6,6,7,7,6,6,7,7, 4,4,5,5,4,4,5,5, 6,6,7,7,6,6,7,7 };
        for (ty = trow0; ty < trow1; ty++) {
            unsigned char *orow = out + (size_t)(ty - trow0) * 8u * w * 4u;
            for (tx = 0; tx < tw; tx++) {
                const unsigned char *tile = src + ((size_t)ty * tw + tx) * 256u;
                unsigned char *o = orow + (size_t)tx * 32u;
                for (k = 0; k < 64u; k++) {
                    uint32_t v;
                    memcpy(&v, tile + k * 4u, 4);
                    v = (v >> 24) | ((v >> 8) & 0xFF00u) |
                        ((v << 8) & 0xFF0000u) | (v << 24);
                    memcpy(o + ((size_t)my[k] * w + mx[k]) * 4u, &v, 4);
                }
            }
        }
        return;
    }
    for (ty = trow0; ty < trow1; ty++) {
        for (tx = 0; tx < tw; tx++) {
            const unsigned char *tile = src + ((size_t)ty * tw + tx) * ts;
            for (k = 0; k < 64u; k++) {
                uint32_t px_x = k & 7u, px_y = k >> 3;
                unsigned char px[4];
                gpu_pica_decode_texel(tile, fmt, px_x, px_y, px);
                memcpy(out + ((((size_t)(ty - trow0) * 8u + px_y) * w +
                               tx * 8u + px_x) * 4u), px, 4);
            }
        }
    }
}

/* Diagnose (HLE_TEXDUMP=ordner): jedes vollstaendig dekodierte Texturbild
 * einmal als <hash>_<breite>x<hoehe>_<format>.rgba ablegen. */
static void tex_dump(const HwTexture *t, uint32_t r0, uint32_t r1, const unsigned char *px)
{
    static const char *dir;
    static int init;
    char p[512];
    uint32_t n = t->width * t->height * 4u;
    FILE *f;
    if (!init) { dir = getenv("HLE_TEXDUMP"); init = 1; }
    if (dir == NULL || !*dir || r0 != 0u || r1 != t->height / 8u) return;
    snprintf(p, sizeof(p), "%s/%016llx_%ux%u_%u.rgba", dir,
             (unsigned long long)fnv1a(px, n), t->width, t->height, t->format);
    f = fopen(p, "rb");
    if (f != NULL) { fclose(f); return; }
    f = fopen(p, "wb");
    if (f == NULL) return;
    fwrite(px, 1, n, f);
    fclose(f);
}

/* Dekodiert das Texturbild nach RGBA8 und laedt es hoch. Ist derselbe
 * Eintrag (Adresse/Format/Groesse) schon hochgeladen, werden nur die
 * Kachelzeilen von der ersten bis zur letzten geaenderten neu dekodiert und
 * per Box hochgeladen (Vergleich mit den gemerkten Quellbytes): der Titel
 * sampelt im 3D-Dialog eine 512x1024-RGBA8-Textur, die das gerade gerenderte
 * 240x400-Ziel enthaelt; je Gast-Frame aendert sich nur dieser Teil.
 * Unveraenderte Quellbytes ergeben unveraenderte Texel: bitgleich zum
 * vollen Upload. */
static int texslot_upload(HwTexSlot *s, const HwDrawState *st, const HwTexture *t)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv;
    unsigned char *stage;
    const unsigned char *src;
    uint32_t ts, tiles, strip, th, r0, r1;
    unsigned long long t0 = 0;

    ts = gpu_pica_tex_tile_size(t->format);
    tiles = (t->width / 8u) * (t->height / 8u);
    if (ts == 0u || tiles == 0u) return 0;
    if (t->width == 0u || t->height == 0u || (uint64_t)tiles * ts > t->bytes)
        return 0;
    src = gv(st->guest_mem + t->offset);
    th = t->height / 8u;
    strip = (t->width / 8u) * ts;             /* Bytes je Kachelzeile */

    if (!s->tex || s->w != t->width || s->h != t->height) {
        if (s->tex) {
            texslot_release(s);
        }
        memset(&td, 0, sizeof(td));
        td.Width = t->width;
        td.Height = t->height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &s->tex)))
            return 0;
        memset(&sv, 0, sizeof(sv));
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        if (FAILED(ID3D11Device_CreateShaderResourceView(
                g_dev, (ID3D11Resource *)s->tex, &sv, &s->srv)))
            return 0;
        s->w = t->width;
        s->h = t->height;
        g_tex_cache_bytes += (unsigned long long)t->width * t->height * 4u;
    }

    if (tex_diag_on()) t0 = hw_now_us();
    r0 = 0u;
    r1 = th;
    if (s->src != NULL && s->src_len == tiles * ts && s->fmt == t->format &&
        s->offset == t->offset) {
        /* Teil-Upload: erste und letzte geaenderte Kachelzeile. */
        while (r0 < th && memcmp(s->src + (size_t)r0 * strip,
                                 src + (size_t)r0 * strip, strip) == 0)
            r0++;
        if (r0 == th) {                       /* Bild unveraendert */
            s->bytes = t->bytes;
            if (t0 != 0ull) g_tex_upload_us += hw_now_us() - t0;
            return 1;
        }
        while (r1 > r0 + 1u && memcmp(s->src + (size_t)(r1 - 1u) * strip,
                                      src + (size_t)(r1 - 1u) * strip, strip) == 0)
            r1--;
    } else {
        free(s->src);
        s->src = (unsigned char *)malloc((size_t)tiles * ts);
        s->src_len = s->src ? tiles * ts : 0u;
    }
    stage = (unsigned char *)malloc((size_t)t->width * (r1 - r0) * 8u * 4u);
    if (!stage) return 0;
    hw_tex_decode_rows(src, t->format, t->width, r0, r1, stage);
    tex_dump(t, r0, r1, stage);
    if (r0 == 0u && r1 == th) {
        ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)s->tex, 0,
                                              NULL, stage, t->width * 4u, 0);
    } else {
        D3D11_BOX box;
        box.left = 0; box.right = t->width;
        box.top = r0 * 8u; box.bottom = r1 * 8u;
        box.front = 0; box.back = 1;
        ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)s->tex, 0,
                                              &box, stage, t->width * 4u, 0);
        g_tex_partial++;
    }
    free(stage);
    if (s->src != NULL)
        memcpy(s->src + (size_t)r0 * strip, src + (size_t)r0 * strip,
               (size_t)(r1 - r0) * strip);
    s->offset = t->offset;
    s->fmt = t->format;
    s->bytes = t->bytes;
    g_tex_uploads++;
    if (t0 != 0ull) g_tex_upload_us += hw_now_us() - t0;
    return 1;
}

/* Sucht einen gueltigen Eintrag mit exakt diesem Schluessel. */
static int texslot_find(const HwTexture *t)
{
    uint32_t key = tex_key(t->offset, t->format, t->width, t->height, t->bytes);
    int i;
    for (i = 0; i < HW_TEX_CACHE_N; i++) {
        HwTexSlot *s = &g_texcache[i];
        if (g_texkey[i] != key) continue;
        if (s->valid && s->offset == t->offset && s->fmt == t->format &&
            s->w == t->width && s->h == t->height && s->bytes == t->bytes)
            return i;
    }
    return -1;
}

/* Freien Platz schaffen (leerer Eintrag, sonst LRU). Eintraege, die in
 * diesem Draw bereits an eine fruehere Einheit gebunden sind, bleiben. */
static int texslot_alloc(const HwTexture *t, int unit)
{
    unsigned long long need = (unsigned long long)t->width * t->height * 4u;
    int i, j, victim = -1;
    uint32_t oldest = 0xFFFFFFFFu;

    for (i = 0; i < HW_TEX_CACHE_N; i++)
        if (!g_texcache[i].valid && g_texcache[i].tex == NULL) { victim = i; break; }
    if (victim < 0) {
        for (i = 0; i < HW_TEX_CACHE_N; i++) {
            int bound = 0;
            for (j = 0; j < unit; j++) if (g_texbind[j] == i) bound = 1;
            if (bound) continue;
            if (g_texcache[i].last_use <= oldest) {
                oldest = g_texcache[i].last_use;
                victim = i;
            }
        }
    }
    if (victim < 0) victim = 0;
    texslot_release(&g_texcache[victim]);
    /* Bytebudget: weitere LRU-Eintraege freigeben, bis der Upload passt. */
    while (need <= HW_TEX_CACHE_BYTES &&
           g_tex_cache_bytes + need > HW_TEX_CACHE_BYTES) {
        int drop = -1;
        uint32_t o = 0xFFFFFFFFu;
        for (i = 0; i < HW_TEX_CACHE_N; i++) {
            int bound = (i == victim);
            for (j = 0; j < unit; j++) if (g_texbind[j] == i) bound = 1;
            if (bound || !g_texcache[i].valid) continue;
            if (g_texcache[i].last_use <= o) { o = g_texcache[i].last_use; drop = i; }
        }
        if (drop < 0) break;
        texslot_release(&g_texcache[drop]);
    }
    return victim;
}

/* Texturfilter NET: vierfaches Bild zum Inhalt des Eintrags; steht der Inhalt
 * seit ein paar Kommandolisten, wird es bestellt. */
static ID3D11ShaderResourceView *tex_upscaled(HwTexSlot *s, const HwDrawState *st, int unit)
{
    const HwTexture *t = &st->tex[unit];
    HwuKey k;
    void *r;
    int want = 0;
    if (s->ov_id || s->ov_id2 || !g_cur_surf || !g_cur_surf->shown) return NULL;
    if (s->up_hash != s->hash) {
        s->up_hash = s->hash;
        s->up_list = g_list_serial;
    }
    if (texpack_on()) {                 /* das Bild aus dem Paket geht vor */
        int ask = 0;
        void *p = texpack_find(s->hash, s->fmt, s->w, s->h, &ask);
        if (p == NULL && ask && g_list_serial - s->up_list >= 6u && s->src != NULL) {
            unsigned char *px = (unsigned char *)malloc((size_t)s->w * s->h * 4u);
            if (px != NULL) {
                hw_tex_decode_rows(s->src, s->fmt, s->w, 0, s->h / 8u, px);
                texpack_ask(s->hash, s->fmt, s->w, s->h, px);
                free(px);
            }
        }
        if (p != NULL) return (ID3D11ShaderResourceView *)p;
    }
    if (!TF_REDRAW(TF_MODE(st))) return NULL;
    memset(&k, 0, sizeof(k));
    k.hash = s->hash;
    k.fmt = s->fmt; k.w = s->w; k.h = s->h;
    k.wrap_s = (int)t->wrap_s; k.wrap_t = (int)t->wrap_t;
    k.opacity = tex_alpha_is_opacity(st, unit);
    k.world = TF_MODE(st) == HW_TEXFILTER_SOFT ? 1 : st->world ? 2 : 0;
    r = hwu_find(&k, &want);
    if (r == NULL && want && g_list_serial - s->up_list >= 6u && s->src != NULL) {
        unsigned char *px = (unsigned char *)malloc((size_t)s->w * s->h * 4u);
        if (px != NULL) {
            hw_tex_decode_rows(s->src, s->fmt, s->w, 0, s->h / 8u, px);
            hwu_add(&k, px);
            free(px);
        }
    }
    return (ID3D11ShaderResourceView *)r;
}

static void bind_textures(const HwDrawState *st)
{
    ID3D11ShaderResourceView *srv[3];
    int i;

    for (i = 0; i < 3; i++) {
        const HwTexture *t = &st->tex[i];
        HwTexSlot *s;
        int idx;

        g_texbind[i] = -1;
        g_up_srv[i] = NULL;
        srv[i] = g_tex_dummy;
        if (t->type != 0u || !t->enabled || t->bytes == 0u ||
            st->guest_mem == NULL ||
            (uint64_t)t->offset + t->bytes > st->guest_size)
            continue;
        /* Schluessel (Adresse, Format, Breite/Hoehe, Bytezahl) kann sich
           innerhalb derselben Kommandoliste aendern: bei JEDEM Draw suchen.
           Der Byte-Hash laeuft hoechstens einmal pro Kommandoliste je
           Textur, bei neuer Texturgeneration oder nach einem
           GX-Schreibzugriff in den Bereich. */
        /* Liegt die Textur (ganz oder teilweise) auf einem noch nicht
           zurueckgelesenen Ziel, brauchen Hash und Upload dessen Bytes
           (Render-to-Texture). Folgeschritt Arbeitspaket 10: ist es genau
           ein RGBA8-Farbergebnis und die Textur RGBA8/RGB8, kommen die
           betroffenen Kachelzeilen statt dessen auf der GPU aus der Kopie
           des Ergebnisses (tex_overlay, bitgleich zum Dekodieren der
           zurueckgelesenen Bytes); sonst wie bisher zuerst lesen. */
        {
            unsigned long long oid = 0, over = 0, oid2 = 0, over2 = 0;
            int pr = g_pub_used ? tex_pub_probe(st, t, &oid, &over, &oid2, &over2) : 0;
            int up = 0;
            if (pr < 0) {
                pub_access_l(st->guest_mem + t->offset, t->bytes, 0, "textur");
                pr = 0;
            }
            idx = texslot_find(t);
            if (idx < 0) {
                idx = texslot_alloc(t, i);
                s = &g_texcache[idx];
                if (!texslot_upload(s, st, t)) {
                    texslot_release(s);
                    continue;
                }
                s->valid = 1;
                g_texkey[idx] = tex_key(t->offset, t->format, t->width, t->height, t->bytes);
                s->hash = fnv1a(gv(st->guest_mem + t->offset), t->bytes);
                s->list_seen = g_list_serial;
                s->gen_seen = st->tex_generation;
                s->stale = 0;
                s->ov_id = s->ov_ver = 0;
                s->ov_id2 = s->ov_ver2 = 0;
                s->force_full = 0;
                g_tex_upload_key++;
                up = 1;
            } else {
                s = &g_texcache[idx];
                /* Overlay eines Ergebnisses, das nicht mehr ansteht (pub_post
                   hat es nicht abgemeldet, z. B. pub_release_all): alles neu. */
                if (pr == 0 && ((s->ov_id != 0ull && !pub_live(s->ov_id)) ||
                                (s->ov_id2 != 0ull && !pub_live(s->ov_id2)))) {
                    s->ov_id = s->ov_id2 = 0;
                    s->force_full = 1;
                }
                if (s->gen_seen != st->tex_generation || s->stale ||
                    s->list_seen != g_list_serial || s->force_full ||
                    (pr > 0 && (s->ov_id != oid || s->ov_ver != over ||
                                s->ov_id2 != oid2 || s->ov_ver2 != over2))) {
                    unsigned long long th = tex_diag_on() ? hw_now_us() : 0ull;
                    uint64_t h = fnv1a(gv(st->guest_mem + t->offset), t->bytes);
                    if (th) g_dg_hash_us += hw_now_us() - th;
                    if (s->force_full) {
                        free(s->src);
                        s->src = NULL;
                        s->src_len = 0;
                        s->force_full = 0;
                        s->hash = ~h;
                    }
                    if (s->hash != h) {
                        if (!texslot_upload(s, st, t)) {
                            texslot_release(s);
                            continue;
                        }
                        s->hash = h;
                        g_tex_upload_hash++;
                        up = 1;
                    }
                    s->list_seen = g_list_serial;
                    s->gen_seen = st->tex_generation;
                    s->stale = 0;
                }
            }
            if (pr > 0 && (up || s->ov_id != oid || s->ov_ver != over ||
                           s->ov_id2 != oid2 || s->ov_ver2 != over2)) {
                if (tex_overlay(s, st, t, oid, oid2)) {
                    s->ov_id = oid;
                    s->ov_ver = over;
                    s->ov_id2 = oid2;
                    s->ov_ver2 = over2;
                } else {
                    /* GPU-Weg nicht moeglich: wie bisher lesen, neu dekodieren. */
                    pub_access_l(st->guest_mem + t->offset, t->bytes, 0, "textur");
                    free(s->src);
                    s->src = NULL;
                    s->src_len = 0;
                    s->ov_id = s->ov_id2 = 0;
                    if (!texslot_upload(s, st, t)) {
                        texslot_release(s);
                        continue;
                    }
                    s->hash = fnv1a(gv(st->guest_mem + t->offset), t->bytes);
                }
            }
        }
        s->last_use = ++g_tex_clock;
        g_texbind[i] = idx;
        srv[i] = s->srv;
        if ((TF_REDRAW(TF_MODE(st)) || texpack_on()) && g_scale > 1) g_up_srv[i] = tex_upscaled(s, st, i);
    }
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 3, srv);
}

/* ---- M17: Hilfspipeline, Oberflaechen, Anzeigeflaechen ----------------- */

/* Vollbild-Dreieck; u0.x = Faktor s. UpPS/UpDPS/UpSPS vergroessern das
 * native Ziel (naechster Nachbar), DtPS rechnet einen DisplayTransfer wie
 * p_display_transfer_run (gpu.c) in interner Aufloesung:
 *   u0 = (s, hs, vs, flip), u1 = (Eingangsformat, Ausgangsformat,
 *   Ausgabezeilen intern, Quellzeilen intern), Formate in DisplayTransfer-
 *   Nummerierung (0 RGBA8, 1 RGB8, 2 RGB565, 3 RGB5A1, 4 RGBA4).
 * Die Ausgabe liegt in Gast-Orientierung: Texel (x, y) = Pixel x der
 * Framebuffer-Zeile y (eine Zeile = eine Bildschirmspalte). */
static const char *k_hlsl_util =
    "cbuffer UtilCB : register(b0) { uint4 u0; uint4 u1; };\n"
    "Texture2D<float4> usrc : register(t0);\n"
    "Texture2D<float> udep : register(t1);\n"
    "Texture2D<uint2> usten : register(t2);\n"
    "float4 FsVS(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 t = float2((id << 1) & 2, id & 2);\n"
    "  return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    "float4 UpPS(float4 p : SV_Position) : SV_Target {\n"
    "  int2 q = int2(p.xy) / (int)u0.x;\n"
    "  return usrc.Load(int3(q, 0));\n"
    "}\n"
    "float UpDPS(float4 p : SV_Position) : SV_Depth {\n"
    "  int2 q = int2(p.xy) / (int)u0.x;\n"
    "  return udep.Load(int3(q, 0));\n"
    "}\n"
    "void UpSPS(float4 p : SV_Position) {\n"
    "  int2 q = int2(p.xy) / (int)u0.x;\n"
    "  uint v = usten.Load(int3(q, 0)).g;\n"
    "  if (((v >> u0.y) & 1u) == 0u) discard;\n"
    "}\n"
    /* Kodieren in das Format und Dekodieren wie p_decode_pixel/fb_decode_pixel
       (Bitreplikation). */
    "uint4 q_fb(uint f, uint4 c) {\n"
    "  if (f == 1u) return uint4(c.rgb, 255u);\n"
    "  if (f == 2u) {\n"
    "    uint3 v = uint3(c.r >> 3, c.g >> 2, c.b >> 3);\n"
    "    return uint4((v.r << 3) | (v.r >> 2), (v.g << 2) | (v.g >> 4), (v.b << 3) | (v.b >> 2), 255u);\n"
    "  }\n"
    "  if (f == 3u) {\n"
    "    uint3 v = c.rgb >> 3;\n"
    "    return uint4((v << 3) | (v >> 2), (c.a >> 7) * 255u);\n"
    "  }\n"
    "  if (f == 4u) { uint4 v = c >> 4; return (v << 4) | v; }\n"
    "  return c;\n"
    "}\n"
    "uint4 dt_fetch(int ix, int iy) {\n"
    "  uint4 c = (uint4)round(usrc.Load(int3(ix, (int)u1.w - 1 - iy, 0)) * 255.0);\n"
    "  return q_fb(u1.x, c);\n"
    "}\n"
    "float4 DtPS(float4 p : SV_Position) : SV_Target {\n"
    "  int X = (int)p.x, Y = (int)p.y;\n"
    "  int yy = (u0.w != 0u) ? ((int)u1.z - 1 - Y) : Y;\n"
    "  int ix = X << u0.y, iy = yy << u0.z;\n"
    "  uint4 c = dt_fetch(ix, iy);\n"
    "  if (u0.y != 0u) {\n"
    "    uint4 c1 = dt_fetch(ix + 1, iy);\n"
    "    if (u0.z != 0u) {\n"
    "      uint4 c2 = dt_fetch(ix, iy + 1);\n"
    "      uint4 c3 = dt_fetch(ix + 1, iy + 1);\n"
    "      c = (c + c1 + c2 + c3) / 4u;\n"
    "    } else {\n"
    "      c = (c + c1) / 2u;\n"
    "    }\n"
    "  }\n"
    "  c = q_fb(u1.y, c);\n"
    "  return float4(c) / 255.0;\n"
    "}\n"
    /* Kantenglaettung (FXAA, eigene Umsetzung nach Lottes): Kante an den
       Helligkeiten der Nachbarn erkennen, beide Enden der Kante suchen und
       quer zu ihr um einen Bruchteil eines Pixels versetzt lesen. Flaechen
       ohne Kante bleiben bitgleich, das Alpha immer. */
    "SamplerState usmp : register(s0);\n"
    "float aa_l(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
    "float aa_at(float2 uv) { return aa_l(usrc.SampleLevel(usmp, uv, 0).rgb); }\n"
    "float4 AaPS(float4 p : SV_Position) : SV_Target {\n"
    "  static const float step_[10] = { 1, 1, 1, 1, 1.5, 2, 2, 2, 4, 8 };\n"
    "  float W, H; usrc.GetDimensions(W, H);\n"
    "  float2 px = 1.0 / float2(W, H), uv = p.xy * px;\n"
    "  float4 c = usrc.Load(int3(int2(p.xy), 0));\n"
    "  float m = aa_l(c.rgb);\n"
    "  float n = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(0, -1)).rgb), s = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(0, 1)).rgb);\n"
    "  float w = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(-1, 0)).rgb), e = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(1, 0)).rgb);\n"
    "  float hi = max(m, max(max(n, s), max(w, e))), lo = min(m, min(min(n, s), min(w, e)));\n"
    "  float range = hi - lo;\n"
    "  if (range < max(0.04, hi * 0.125)) return c;\n"
    "  float nw = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(-1, -1)).rgb), ne = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(1, -1)).rgb);\n"
    "  float sw = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(-1, 1)).rgb), se = aa_l(usrc.SampleLevel(usmp, uv, 0, int2(1, 1)).rgb);\n"
    /* Risse: wo Bodenteile nicht dieselben Ecken haben, scheint in hoher
       Aufloesung vereinzelt der schwarze Grund durch. */
    "  if (max(c.r, max(c.g, c.b)) < 0.02) {\n"
    "    float h2 = max(max(max(n, s), max(w, e)), max(max(nw, ne), max(sw, se)));\n"
    "    float l2_ = min(min(min(n, s), min(w, e)), min(min(nw, ne), min(sw, se)));\n"
    "    if (l2_ > 0.15 && h2 - l2_ < 0.25)\n"
    "      return float4(0.5 * (usrc.Load(int3(int2(p.xy) - int2(1, 1), 0)).rgb + usrc.Load(int3(int2(p.xy) + int2(1, 1), 0)).rgb), c.a);\n"
    "  }\n"
    "  float eh = abs(nw + sw - 2 * w) + 2 * abs(n + s - 2 * m) + abs(ne + se - 2 * e);\n"
    "  float ev = abs(nw + ne - 2 * n) + 2 * abs(w + e - 2 * m) + abs(sw + se - 2 * s);\n"
    "  bool hz = eh >= ev;\n"
    "  float l1 = hz ? n : w, l2 = hz ? s : e, g1 = abs(l1 - m), g2 = abs(l2 - m);\n"
    "  bool first = g1 >= g2;\n"
    "  float2 acr = hz ? float2(0, px.y) : float2(px.x, 0), alo = hz ? float2(px.x, 0) : float2(0, px.y);\n"
    "  if (first) acr = -acr;\n"
    "  float avg = 0.5 * ((first ? l1 : l2) + m), g = 0.25 * max(g1, g2);\n"
    "  float2 b = uv + 0.5 * acr;\n"
    "  float d1 = 0, d2 = 0, e1 = 0, e2 = 0; bool r1 = false, r2 = false;\n"
    "  [loop] for (int i = 0; i < 10 && !(r1 && r2); i++) {\n"
    "    if (!r1) { d1 += step_[i]; e1 = aa_at(b - alo * d1) - avg; r1 = abs(e1) >= g; }\n"
    "    if (!r2) { d2 += step_[i]; e2 = aa_at(b + alo * d2) - avg; r2 = abs(e2) >= g; }\n"
    "  }\n"
    "  bool near1 = d1 < d2;\n"
    "  bool good = ((near1 ? e1 : e2) < 0) != (m - avg < 0);\n"
    "  float off = good ? 0.5 - min(d1, d2) / (d1 + d2) : 0;\n"
    "  float sub = saturate(abs((2 * (n + s + w + e) + nw + ne + sw + se) / 12 - m) / range);\n"
    "  sub = smoothstep(0, 1, sub); off = max(off, 0.5 * sub * sub);\n"
    "  return float4(usrc.SampleLevel(usmp, uv + acr * off, 0).rgb, c.a);\n"
    "}\n"
    /* OvPS (tex_overlay): Kachelzeilen einer RGBA8/RGB8-Textur, deren Bytes
       teils in ausstehenden Ergebnissen liegen. Fenster A: ein RGBA8-Ziel
       (GPU-Kopie usrc). u0 = (Texturbreite, Format, Bytes je Texel,
       Byteabstand Zeilenanfang - Zielanfang), u1 = (Fensterende, Zielbreite,
       Zielhoehe, Fensteranfang), Fenster ab Zielanfang (pub_trim). Ziel-Byte
       rel im Fenster: Pixel rel/4 in Morton-Kacheln (Umkehrung von
       color_to_guest), Kanal rel%4 in der Gastreihenfolge A, B, G, R; Zeile yp
       liegt in D3D bei h-1-yp. Fenster B (Arbeitspaket 13): ein verzoegerter
       DisplayTransfer (gekachelt -> linear, RGBA8-Eingang) mit GPU-Kopie
       seiner Quelle (usrc2, ein RGBA8-Ziel): u2 = (Byteabstand Zeilenanfang -
       Transferziel, Fensterende, Fensteranfang, 1 = vorhanden), u3 =
       (Quellbreite, Quellhoehe, Quelloffset im Ziel), u4 = (Ausgangsformat,
       Flip, Scaling), u5 = (Ausgabebreite >> hs, -hoehe >> vs,
       Eingangsbreite). Das Byte rechnet derselbe Ablauf wie
       gpu_pica_display_transfer_buf (Quellpixel, Mittelung, Kodierung);
       Bytes, die der Transfer nicht schreibt, und alle anderen kommen aus den
       Gastbytes (uraw). Dekodieren wie gpu_pica_decode_texel. */
    "ByteAddressBuffer uraw : register(t3);\n"
    "Texture2D<float4> usrc2 : register(t4);\n"
    "cbuffer OvCB : register(b1) { uint4 u2; uint4 u3; uint4 u4; uint4 u5; };\n"
    "uint tgt_byte(Texture2D<float4> t, uint tw, uint th, uint rel) {\n"
    "  uint P = rel >> 2, ch = rel & 3u, m = P & 63u, tl = P >> 6;\n"
    "  uint tpr = tw >> 3;\n"
    "  uint x = (tl % tpr) * 8u + ((m & 1u) | ((m >> 1) & 2u) | ((m >> 2) & 4u));\n"
    "  uint yp = (tl / tpr) * 8u + (((m >> 1) & 1u) | ((m >> 2) & 2u) | ((m >> 3) & 4u));\n"
    "  uint4 px = (uint4)round(t.Load(int3((int)x, (int)th - 1 - (int)yp, 0)) * 255.0);\n"
    "  return ch == 0u ? px.a : (ch == 1u ? px.b : (ch == 2u ? px.g : px.r));\n"
    "}\n"
    /* RGBA8-Quellpixel ab Byte o der Transferquelle (p_decode_pixel Format 0) */
    "uint4 b_pix(uint o) {\n"
    "  return uint4(tgt_byte(usrc2, u3.x, u3.y, o + 3u), tgt_byte(usrc2, u3.x, u3.y, o + 2u),\n"
    "               tgt_byte(usrc2, u3.x, u3.y, o + 1u), tgt_byte(usrc2, u3.x, u3.y, o));\n"
    "}\n"
    /* Byte rel des Transferziels; 256 = vom Transfer nicht beschrieben */
    "uint dt_byte(uint rel) {\n"
    "  uint f = u4.x, bpp = f == 0u ? 4u : (f == 1u ? 3u : 2u);\n"
    "  uint P = rel / bpp, ch = rel - P * bpp, ow = u5.x, oh = u5.y;\n"
    "  if (P >= ow * oh) return 256u;\n"
    "  uint x = P % ow, oy = P / ow;\n"
    "  uint y = u4.y != 0u ? oh - oy - 1u : oy;\n"
    "  uint hs = u4.z != 0u ? 1u : 0u, vs = u4.z == 2u ? 1u : 0u;\n"
    "  uint ix = x << hs, iy = y << vs;\n"
    "  uint mo = (ix & 1u) | ((ix & 2u) << 1) | ((ix & 4u) << 2) |\n"
    "            ((iy & 1u) << 1) | ((iy & 2u) << 2) | ((iy & 4u) << 3);\n"
    "  uint so = u3.z + (mo + (ix >> 3) * 64u) * 4u + (iy & ~7u) * u5.z * 4u;\n"
    "  uint4 c = b_pix(so);\n"
    "  if (u4.z == 1u) c = (c + b_pix(so + 4u)) / 2u;\n"
    "  else if (u4.z == 2u) c = (c + b_pix(so + 4u) + b_pix(so + 8u) + b_pix(so + 12u)) / 4u;\n"
    "  uint v;\n"
    "  if (f == 0u) return ch == 0u ? c.a : (ch == 1u ? c.b : (ch == 2u ? c.g : c.r));\n"
    "  if (f == 1u) return ch == 0u ? c.b : (ch == 1u ? c.g : c.r);\n"
    "  if (f == 2u) v = ((c.r >> 3) << 11) | ((c.g >> 2) << 5) | (c.b >> 3);\n"
    "  else if (f == 3u) v = ((c.r >> 3) << 11) | ((c.g >> 3) << 6) | ((c.b >> 3) << 1) | (c.a >> 7);\n"
    "  else v = ((c.r >> 4) << 12) | ((c.g >> 4) << 8) | ((c.b >> 4) << 4) | (c.a >> 4);\n"
    "  return ch == 0u ? (v & 0xFFu) : (v >> 8);\n"
    "}\n"
    "uint ov_byte(int b) {\n"
    "  int rel = b + asint(u0.w);\n"
    "  if (rel >= (int)u1.w && rel < (int)u1.x) return tgt_byte(usrc, u1.y, u1.z, (uint)rel);\n"
    "  int r2 = b + asint(u2.x);\n"
    "  if (u2.w != 0u && r2 >= (int)u2.z && r2 < (int)u2.y) {\n"
    "    uint v = dt_byte((uint)r2);\n"
    "    if (v < 256u) return v;\n"
    "  }\n"
    "  return (uraw.Load((uint)b & ~3u) >> (((uint)b & 3u) * 8u)) & 0xFFu;\n"
    "}\n"
    "float4 OvPS(float4 p : SV_Position) : SV_Target {\n"
    "  uint X = (uint)p.x, Y = (uint)p.y;\n"
    "  uint tl = (Y >> 3) * (u0.x >> 3) + (X >> 3);\n"
    "  uint mo = (X & 1u) | ((X & 2u) << 1) | ((X & 4u) << 2) |\n"
    "            ((Y & 1u) << 1) | ((Y & 2u) << 2) | ((Y & 4u) << 3);\n"
    "  int b = (int)((tl * 64u + mo) * u0.z);\n"
    "  uint4 c;\n"
    "  if (u0.y == 0u) c = uint4(ov_byte(b + 3), ov_byte(b + 2), ov_byte(b + 1), ov_byte(b));\n"
    "  else c = uint4(ov_byte(b + 2), ov_byte(b + 1), ov_byte(b), 255u);\n"
    "  return float4(c) / 255.0;\n"
    "}\n";

static ID3D11PixelShader *util_ps(const char *entry)
{
    ID3DBlob *b = NULL, *err = NULL;
    ID3D11PixelShader *ps = NULL;
    if (FAILED(g_pfn_d3d_compile(k_hlsl_util, strlen(k_hlsl_util), "hw_util", NULL, NULL,
                                 entry, "ps_5_0", 0, 0, &b, &err))) {
        if (err) {
            fprintf(stderr, "[hw] %s: %s\n", entry, (char *)ID3D10Blob_GetBufferPointer(err));
            ID3D10Blob_Release(err);
        }
        return NULL;
    }
    if (FAILED(ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b),
                                              ID3D10Blob_GetBufferSize(b), NULL, &ps)))
        ps = NULL;
    ID3D10Blob_Release(b);
    return ps;
}

static int g_aa;
static ID3D11PixelShader *g_aa_ps;
static ID3D11SamplerState *g_aa_smp;
static ID3D11DeviceContext *g_aa_dc;      /* Zustand des Batches bleibt stehen */

static void aa_init(void)
{
    D3D11_SAMPLER_DESC sm;
    memset(&sm, 0, sizeof(sm));
    sm.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_aa_ps = util_ps("AaPS");
    if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &sm, &g_aa_smp))) g_aa_smp = NULL;
    if (FAILED(ID3D11Device_CreateDeferredContext(g_dev, 0, &g_aa_dc))) g_aa_dc = NULL;
}

static void aa_release(void)
{
    if (g_aa_ps) { ID3D11PixelShader_Release(g_aa_ps); g_aa_ps = NULL; }
    if (g_aa_smp) { ID3D11SamplerState_Release(g_aa_smp); g_aa_smp = NULL; }
    if (g_aa_dc) { ID3D11DeviceContext_Release(g_aa_dc); g_aa_dc = NULL; }
}

static int util_init(void)
{
    ID3DBlob *b = NULL, *err = NULL;
    D3D11_BUFFER_DESC bd;
    D3D11_DEPTH_STENCIL_DESC ds;
    D3D11_RASTERIZER_DESC rd;
    D3D11_BLEND_DESC bl;
    int i;
    if (FAILED(g_pfn_d3d_compile(k_hlsl_util, strlen(k_hlsl_util), "hw_util", NULL, NULL,
                                 "FsVS", "vs_5_0", 0, 0, &b, &err))) {
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    if (FAILED(ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(b),
                                               ID3D10Blob_GetBufferSize(b), NULL, &g_fs_vs))) {
        ID3D10Blob_Release(b);
        return 0;
    }
    ID3D10Blob_Release(b);
    g_up_ps = util_ps("UpPS");
    g_upd_ps = util_ps("UpDPS");
    g_ups_ps = util_ps("UpSPS");
    g_dt_ps = util_ps("DtPS");
    if (!g_up_ps || !g_upd_ps || !g_ups_ps || !g_dt_ps) return 0;
    /* Optional: ohne sie keine Kantenglaettung */
    aa_init();
    /* Optional (ohne: Texturen ueber ausstehenden Zielen werden gelesen). */
    g_ov_ps = util_ps("OvPS");
    {
        D3D11_BUFFER_DESC ob;
        memset(&ob, 0, sizeof(ob));
        ob.ByteWidth = 64;
        ob.Usage = D3D11_USAGE_DYNAMIC;
        ob.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        ob.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &ob, NULL, &g_ov_cb))) g_ov_cb = NULL;
    }
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = 32;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_util_cb))) return 0;
    memset(&ds, 0, sizeof(ds));
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &ds, &g_dss_upd))) return 0;
    for (i = 0; i < 8; i++) {
        memset(&ds, 0, sizeof(ds));
        ds.DepthEnable = FALSE;
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ds.StencilEnable = TRUE;
        ds.StencilReadMask = 0xFF;
        ds.StencilWriteMask = (UINT8)(1u << i);
        ds.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
        ds.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
        ds.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
        ds.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
        ds.BackFace = ds.FrontFace;
        if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &ds, &g_dss_ups[i]))) return 0;
    }
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    if (FAILED(ID3D11Device_CreateRasterizerState(g_dev, &rd, &g_rs_util))) return 0;
    memset(&bl, 0, sizeof(bl));
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bl, &g_bs_util))) return 0;
    return 1;
}

static void util_release(void)
{
    int i;
    if (g_fs_vs) { ID3D11VertexShader_Release(g_fs_vs); g_fs_vs = NULL; }
    if (g_up_ps) { ID3D11PixelShader_Release(g_up_ps); g_up_ps = NULL; }
    if (g_upd_ps) { ID3D11PixelShader_Release(g_upd_ps); g_upd_ps = NULL; }
    if (g_ups_ps) { ID3D11PixelShader_Release(g_ups_ps); g_ups_ps = NULL; }
    if (g_dt_ps) { ID3D11PixelShader_Release(g_dt_ps); g_dt_ps = NULL; }
    if (g_ov_ps) { ID3D11PixelShader_Release(g_ov_ps); g_ov_ps = NULL; }
    if (g_ov_cb) { ID3D11Buffer_Release(g_ov_cb); g_ov_cb = NULL; }
    aa_release();
    if (g_util_cb) { ID3D11Buffer_Release(g_util_cb); g_util_cb = NULL; }
    if (g_dss_upd) { ID3D11DepthStencilState_Release(g_dss_upd); g_dss_upd = NULL; }
    for (i = 0; i < 8; i++)
        if (g_dss_ups[i]) { ID3D11DepthStencilState_Release(g_dss_ups[i]); g_dss_ups[i] = NULL; }
    if (g_rs_util) { ID3D11RasterizerState_Release(g_rs_util); g_rs_util = NULL; }
    if (g_bs_util) { ID3D11BlendState_Release(g_bs_util); g_bs_util = NULL; }
}

/* Gemeinsamer Zustand fuer einen Vollbild-Durchgang (der naechste HW-Draw
 * bindet seinen Zustand ohnehin vollstaendig neu: hw_begin_draw_impl). */
static void util_pass(int w, int h, ID3D11PixelShader *ps, const uint32_t u[8])
{
    D3D11_VIEWPORT vp;
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_util_cb, 0,
                                          D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        memcpy(map.pData, u, 32);
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_util_cb, 0);
    }
    memset(&vp, 0, sizeof(vp));
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(g_ctx, g_rs_util);
    ID3D11DeviceContext_IASetInputLayout(g_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_fs_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_util_cb);
    ID3D11DeviceContext_OMSetBlendState(g_ctx, g_bs_util, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_Draw(g_ctx, 3, 0);
}

static void util_unbind(void)
{
    ID3D11ShaderResourceView *null3[3] = { NULL, NULL, NULL };
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 3, null3);
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
    g_batch_ok = 0;
}

static void surf_mid_free(HwSurf *s)
{
    int m;
    for (m = 0; m < HW_INTERP_MAX; m++) {
        if (s->msrv[m]) { ID3D11ShaderResourceView_Release(s->msrv[m]); s->msrv[m] = NULL; }
        if (s->mrtv[m]) { ID3D11RenderTargetView_Release(s->mrtv[m]); s->mrtv[m] = NULL; }
        if (s->mctex[m]) { ID3D11Texture2D_Release(s->mctex[m]); s->mctex[m] = NULL; }
        if (s->mdsv[m]) { ID3D11DepthStencilView_Release(s->mdsv[m]); s->mdsv[m] = NULL; }
        if (s->mdtex[m]) { ID3D11Texture2D_Release(s->mdtex[m]); s->mdtex[m] = NULL; }
    }
    s->mid_n = 0;
}

static void surf_free(HwSurf *s)
{
    surf_mid_free(s);
    if (s->csrv) { ID3D11ShaderResourceView_Release(s->csrv); s->csrv = NULL; }
    if (s->crtv) { ID3D11RenderTargetView_Release(s->crtv); s->crtv = NULL; }
    if (s->ctex) { ID3D11Texture2D_Release(s->ctex); s->ctex = NULL; }
    if (s->dsv) { ID3D11DepthStencilView_Release(s->dsv); s->dsv = NULL; }
    if (s->dtex) { ID3D11Texture2D_Release(s->dtex); s->dtex = NULL; }
    if (g_cur_surf == s) g_cur_surf = NULL;
    memset(s, 0, sizeof(*s));
}

static void disp_mid_free(HwDisp *d)
{
    int m;
    for (m = 0; m < HW_INTERP_MAX; m++) {
        if (d->msrv[m]) { ID3D11ShaderResourceView_Release(d->msrv[m]); d->msrv[m] = NULL; }
        if (d->mrtv[m]) { ID3D11RenderTargetView_Release(d->mrtv[m]); d->mrtv[m] = NULL; }
        if (d->mtex[m]) { ID3D11Texture2D_Release(d->mtex[m]); d->mtex[m] = NULL; }
    }
    d->mid_n = 0;
}

static void disp_free(HwDisp *d)
{
    disp_mid_free(d);
    if (d->srv) { ID3D11ShaderResourceView_Release(d->srv); d->srv = NULL; }
    if (d->rtv) { ID3D11RenderTargetView_Release(d->rtv); d->rtv = NULL; }
    if (d->tex) { ID3D11Texture2D_Release(d->tex); d->tex = NULL; }
    memset(d, 0, sizeof(*d));
}

static void surf_release_all(void)
{
    int i;
    for (i = 0; i < HW_SURF_N; i++) surf_free(&g_surf[i]);
    for (i = 0; i < HW_DISP_N; i++) disp_free(&g_disp[i]);
    if (g_hr_shadow_srv) { ID3D11ShaderResourceView_Release(g_hr_shadow_srv); g_hr_shadow_srv = NULL; }
    if (g_hr_shadow) { ID3D11Texture2D_Release(g_hr_shadow); g_hr_shadow = NULL; }
    g_hr_shadow_w = g_hr_shadow_h = 0;
    g_cur_surf = NULL;
}

static int tex_rt_srv(int w, int h, ID3D11Texture2D **tex, ID3D11RenderTargetView **rtv,
                      ID3D11ShaderResourceView **srv)
{
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (rtv ? D3D11_BIND_RENDER_TARGET : 0);
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, tex))) { *tex = NULL; return 0; }
    if (rtv && FAILED(ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)*tex,
                                                          NULL, rtv))) { *rtv = NULL; return 0; }
    if (srv && FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)*tex,
                                                            NULL, srv))) { *srv = NULL; return 0; }
    return 1;
}

/* Laenge des Farb-/Tiefenpuffers im Gast (0 = nicht vollstaendig adressierbar). */
static uint32_t surf_color_len(const HwDrawState *st, int w, int h)
{
    uint64_t n = (uint64_t)w * (uint64_t)h * fmt_bpp(st->color_format);
    return (st->color_mem != NULL && n <= st->color_size) ? (uint32_t)n : 0u;
}
static uint32_t surf_depth_len(const HwDrawState *st, int w, int h)
{
    uint64_t n = (uint64_t)w * (uint64_t)h * depth_bpp(st->depth_format);
    return (st->depth_mem != NULL && n <= st->depth_size) ? (uint32_t)n : 0u;
}

/* Hochskalierte Tiefe/Stencil aus dem nativen Ziel (s > 1). */
static void surf_upscale_depth(HwSurf *sf)
{
    uint32_t u[8] = {0};
    int s = g_scale, b;
    u[0] = (uint32_t)s;
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, sf->dsv);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 1, 1, &g_depth_srv);
    ID3D11DeviceContext_OMSetDepthStencilState(g_ctx, g_dss_upd, 0);
    util_pass(sf->w * s, sf->h * s, g_upd_ps, u);
    if (sf->depth_fmt == 3u && g_stencil_srv) {
        ID3D11DeviceContext_ClearDepthStencilView(g_ctx, sf->dsv, D3D11_CLEAR_STENCIL, 0.0f, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 2, 1, &g_stencil_srv);
        for (b = 0; b < 8; b++) {
            u[1] = (uint32_t)b;
            ID3D11DeviceContext_OMSetDepthStencilState(g_ctx, g_dss_ups[b], 0xFF);
            util_pass(sf->w * s, sf->h * s, g_ups_ps, u);
        }
    }
    util_unbind();
}

/* Tiefenflaeche in interner Aufloesung. */
static int surf_depth_tex(const HwSurf *sf, ID3D11Texture2D **tex, ID3D11DepthStencilView **dsv)
{
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)(sf->w * g_scale); td.Height = (UINT)(sf->h * g_scale);
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = depth_dxgi(sf->depth_fmt);
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    return SUCCEEDED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, tex)) &&
           SUCCEEDED(ID3D11Device_CreateDepthStencilView(g_dev, (ID3D11Resource *)*tex, NULL, dsv));
}

/* Zwischenbild-Flaechen anlegen bzw. auf den Stand der Oberflaeche bringen
 * (color/depth: diese Seite wurde gerade neu aus dem Gast gefuellt). */
static void surf_mid_sync(HwSurf *sf, int color, int depth)
{
    int m;
    if (g_scale <= 1 || g_mid_n == 0 || !g_vs_mid || !g_layout_mid) return;
    if (sf->mid_n != g_mid_n) {
        surf_mid_free(sf);
        for (m = 0; m < g_mid_n; m++)
            if (!tex_rt_srv(sf->w * g_scale, sf->h * g_scale, &sf->mctex[m], &sf->mrtv[m],
                            &sf->msrv[m]) ||
                !surf_depth_tex(sf, &sf->mdtex[m], &sf->mdsv[m])) {
                surf_mid_free(sf);
                return;
            }
        sf->mid_n = g_mid_n;
        color = depth = 1;
    }
    for (m = 0; m < sf->mid_n; m++) {
        if (color) ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)sf->mctex[m],
                                                    (ID3D11Resource *)sf->ctex);
        if (depth) ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)sf->mdtex[m],
                                                    (ID3D11Resource *)sf->dtex);
    }
}

/* Aufruf am Ende von create_targets (natives Ziel frisch aus dem Gast). */
static void surf_attach(const HwDrawState *st)
{
    HwSurf *sf = NULL;
    int i, w = g_target_w, h = g_target_h, s = g_scale, fresh_c = 0, fresh_d = 0;
    uint32_t clen, dlen;
    uint64_t ch = 0, dh = 0;

    g_cur_surf = NULL;
    if (!g_fs_vs || w <= 0 || h <= 0) return;
    for (i = 0; i < HW_SURF_N; i++) {
        HwSurf *t = &g_surf[i];
        if (t->valid && t->color_mem == st->color_mem && t->depth_mem == st->depth_mem &&
            t->color_fmt == st->color_format && t->depth_fmt == st->depth_format &&
            t->w == w && t->h == h) { sf = t; break; }
    }
    if (sf == NULL) {
        HwSurf *lru = &g_surf[0];
        for (i = 0; i < HW_SURF_N; i++) {
            if (!g_surf[i].valid) { lru = &g_surf[i]; break; }
            if (g_surf[i].last_use < lru->last_use) lru = &g_surf[i];
        }
        sf = lru;
        surf_free(sf);
        sf->color_mem = st->color_mem;
        sf->depth_mem = st->depth_mem;
        sf->color_fmt = st->color_format;
        sf->depth_fmt = st->depth_format;
        sf->w = w;
        sf->h = h;
        if (!tex_rt_srv(w * s, h * s, &sf->ctex, &sf->crtv, &sf->csrv)) { surf_free(sf); return; }
        if (s > 1) {
            if (!surf_depth_tex(sf, &sf->dtex, &sf->dsv)) {
                surf_free(sf);
                return;
            }
        }
        sf->valid = 1;
    }
    if (!sf->shown) {
        /* Zwischenziel, das noch nie Quelle eines DisplayTransfers war
           (z. B. die 3D-Figuren im Dialog): die Oberflaeche wird weder
           gezeichnet (hr_active) noch gelesen (hw_display_transfer nimmt
           beim ersten Mal den CPU-Weg und setzt shown). Kein Hash, kein
           Vergroessern bzw. Kopieren (Arbeitspaket 8: bei Skala 3 kosteten
           Farb-, Tiefen- und 8 Stencil-Durchgaenge in 1536x2400 je Laden). */
        sf->cvalid = 0;
        sf->dvalid = 0;
        sf->last_use = ++g_surf_clock;
        g_cur_surf = sf;
        return;
    }
    clen = surf_color_len(st, w, h);
    dlen = surf_depth_len(st, w, h);
    /* Hashes nur, wo sie gebraucht werden (Arbeitspaket 8): Hat der
       Zielcache das Ziel ohne Laden uebernommen (g_tgt_reused), sind die
       Gastbytes gleich denen beim letzten Rueckschreiben, und genau ueber
       diese hat surf_after_flush chash/dhash gebildet. Tiefe vergleicht nur
       die interne Aufloesung (s > 1). */
    if (g_tgt_reused && sf->cvalid && clen != 0u && clen == sf->clen) {
        ch = sf->chash;
    } else if (clen) {
        ch = fnv1a(gv(st->color_mem), clen);
    }
    if (s > 1) {
        if (g_tgt_reused && sf->dvalid && dlen != 0u && dlen == sf->dlen)
            dh = sf->dhash;
        else if (dlen)
            dh = fnv1a(gv(st->depth_mem), dlen);
    }
    if (!(sf->cvalid && clen != 0u && clen == sf->clen && ch == sf->chash)) {
        if (s > 1) {
            uint32_t u[8] = {0};
            u[0] = (uint32_t)s;
            ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &sf->crtv, NULL);
            ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &g_color_srv);
            util_pass(w * s, h * s, g_up_ps, u);
            util_unbind();
        } else {
            ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)sf->ctex,
                                             (ID3D11Resource *)g_color_tex);
        }
        sf->chash = ch;
        sf->clen = clen;
        sf->cvalid = (clen != 0u);
        fresh_c = 1;
    }
    if (s > 1 && !(sf->dvalid && dlen != 0u && dlen == sf->dlen && dh == sf->dhash)) {
        surf_upscale_depth(sf);
        sf->dhash = dh;
        sf->dlen = dlen;
        sf->dvalid = (dlen != 0u);
        fresh_d = 1;
    }
    surf_mid_sync(sf, fresh_c, fresh_d);
    sf->last_use = ++g_surf_clock;
    g_cur_surf = sf;
    if (s > 1 && (g_hr_shadow_w != w * s || g_hr_shadow_h != h * s)) {
        if (g_hr_shadow_srv) { ID3D11ShaderResourceView_Release(g_hr_shadow_srv); g_hr_shadow_srv = NULL; }
        if (g_hr_shadow) { ID3D11Texture2D_Release(g_hr_shadow); g_hr_shadow = NULL; }
        g_hr_shadow_w = g_hr_shadow_h = 0;
        if (tex_rt_srv(w * s, h * s, &g_hr_shadow, NULL, &g_hr_shadow_srv)) {
            g_hr_shadow_w = w * s;
            g_hr_shadow_h = h * s;
        }
    }
}

/* Nach dem Veroeffentlichen (hw_publish_l): Oberflaeche und Gast stimmen
 * ueberein, sobald die Ergebnisse cid (Farbe) bzw. did (Tiefe, 0 = nicht
 * geschrieben) im Gast stehen. Die Hashes chash/dhash bildet pub_post erst
 * dann aus den Gastbytes (bis dahin sind die Seiten geschuetzt, also
 * unveraendert). */
static void surf_after_publish(unsigned long long cid, unsigned long long did)
{
    HwSurf *sf = g_cur_surf;
    if (sf == NULL || !sf->valid) return;
    if (!sf->shown) {               /* siehe surf_attach */
        sf->hr_skipped = 0;
        sf->cvalid = 0;
        sf->dvalid = 0;
        sf->cpend = sf->dpend = 0;
        sf->last_use = ++g_surf_clock;
        return;
    }
    if (g_scale == 1)
        ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)sf->ctex,
                                         (ID3D11Resource *)g_color_tex);
    if (g_scale > 1 && sf->hr_skipped) {
        /* interne Kopie nicht mitgerendert: beim naechsten Laden neu
           vergroessern, bis dahin kein GPU-Transfer aus ihr */
        sf->hr_skipped = 0;
        sf->cvalid = 0;
        sf->dvalid = 0;
        sf->cpend = sf->dpend = 0;
        sf->last_use = ++g_surf_clock;
        return;
    }
    sf->clen = surf_color_len(&g_state, g_target_w, g_target_h);
    sf->cvalid = (sf->clen != 0u);
    sf->cpend = cid;
    if (did != 0ull && g_scale > 1) {
        sf->dlen = surf_depth_len(&g_state, g_target_w, g_target_h);
        sf->dvalid = (sf->dlen != 0u);
        sf->dpend = did;
    }
    sf->last_use = ++g_surf_clock;
}

/* ---- Texturfilter der internen Aufloesung ------------------------------ */
/* Uebersetzen dauert einige Sekunden (der Pixelshader ist gross): es laeuft
 * ab hw_set_texture_filter in einem eigenen Thread, waehrend der Port das
 * Spiel startet; bis zum Ende zeigt der interne Durchgang ungefiltert. Mit
 * hw_texture_filter_sync(1) (--deterministic, Selbsttest) wartet der erste
 * gefilterte Durchgang stattdessen: Bildfolge unabhaengig vom Compiler. */
static HANDLE g_filt_thread;
static int g_filt_sync;              /* hw_texture_filter_sync: warten statt ungefiltert */
static ID3DBlob *g_filt_blob[2], *g_filt_err;
static HRESULT g_filt_hr;
/* Bytecode der Filter-Variante (PS, GS): aus dem Plattencache oder aus
 * g_filt_blob kopiert. */
static unsigned char *g_filt_code[2];
static size_t g_filt_size[2];

/* Plattencache: <exe-Ordner>\shadercache\texfilter-<hash>-{ps,gs}.bin. Der
 * Schluessel haengt am HLSL-Quelltext, den Makros und dem Shadermodell; ein
 * geaenderter Shader legt neue Dateien an. Nur Host-Daten (unser eigener
 * Shader), kein Gastzustand; die Bytecodes sind dieselben wie frisch
 * uebersetzt. Spart die ~13 s Uebersetzung bei jedem Start. */
static void filt_cache_path(char *out, size_t n, const char *kind)
{
    char exe[MAX_PATH];
    char *slash;
    uint64_t h = fnv1a((const unsigned char *)k_hlsl, (uint32_t)strlen(k_hlsl));
    h ^= 0x54455846494C5431ULL;          /* "TEXFILT1": Makros/Modell ps_5_0/gs_5_0 */
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (len == 0 || len >= sizeof(exe) || (slash = strrchr(exe, '\\')) == NULL) {
        snprintf(out, n, "shadercache\\texfilter-%016llx-%s.bin", (unsigned long long)h, kind);
        return;
    }
    *slash = '\0';
    snprintf(out, n, "%s\\shadercache\\texfilter-%016llx-%s.bin", exe,
             (unsigned long long)h, kind);
}

static int filt_cache_load(int i, const char *kind)
{
    char p[MAX_PATH + 96];
    FILE *f;
    long sz;
    filt_cache_path(p, sizeof(p), kind);
    f = fopen(p, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return 0;
    }
    g_filt_code[i] = (unsigned char *)malloc((size_t)sz);
    if (!g_filt_code[i] || fread(g_filt_code[i], 1, (size_t)sz, f) != (size_t)sz) {
        free(g_filt_code[i]);
        g_filt_code[i] = NULL;
        fclose(f);
        return 0;
    }
    fclose(f);
    g_filt_size[i] = (size_t)sz;
    return 1;
}

static void filt_cache_store(int i, const char *kind)
{
    char p[MAX_PATH + 96], tmp[MAX_PATH + 112], *slash;
    FILE *f;
    filt_cache_path(p, sizeof(p), kind);
    snprintf(tmp, sizeof(tmp), "%s", p);
    slash = strrchr(tmp, '\\');
    if (slash) { *slash = '\0'; CreateDirectoryA(tmp, NULL); }
    /* erst in eine Temporaerdatei, dann umbenennen: kein halber Cache */
    snprintf(tmp, sizeof(tmp), "%s.%lu.tmp", p, (unsigned long)GetCurrentProcessId());
    f = fopen(tmp, "wb");
    if (!f) return;
    if (fwrite(g_filt_code[i], 1, g_filt_size[i], f) != g_filt_size[i]) {
        fclose(f);
        DeleteFileA(tmp);
        return;
    }
    fclose(f);
    if (!MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
}

static void filt_code_from_blob(int i)
{
    size_t n = ID3D10Blob_GetBufferSize(g_filt_blob[i]);
    g_filt_code[i] = (unsigned char *)malloc(n);
    if (!g_filt_code[i]) return;
    memcpy(g_filt_code[i], ID3D10Blob_GetBufferPointer(g_filt_blob[i]), n);
    g_filt_size[i] = n;
}

static DWORD WINAPI filt_compile_thread(LPVOID arg)
{
    static const D3D_SHADER_MACRO defs[2] = { { "HW_TEXFILTER", "1" }, { NULL, NULL } };
    (void)arg;
    if (!vkd_active() && filt_cache_load(0, "ps") && filt_cache_load(1, "gs")) {
        g_filt_hr = S_OK;
        return 0;
    }
    free(g_filt_code[0]); g_filt_code[0] = NULL;
    free(g_filt_code[1]); g_filt_code[1] = NULL;
    if (!g_pfn_d3d_compile) { g_filt_hr = E_FAIL; return 0; }
    g_filt_hr = g_pfn_d3d_compile(k_hlsl, strlen(k_hlsl), "pica_hw_filt", defs, NULL,
                                  "PSMain", "ps_5_0", 0, 0, &g_filt_blob[0], &g_filt_err);
    if (SUCCEEDED(g_filt_hr))
        g_filt_hr = g_pfn_d3d_compile(k_hlsl, strlen(k_hlsl), "pica_hw_filt", defs, NULL,
                                      "GSMain", "gs_5_0", 0, 0, &g_filt_blob[1], &g_filt_err);
    if (SUCCEEDED(g_filt_hr) && g_filt_blob[0] && g_filt_blob[1]) {
        filt_code_from_blob(0);
        filt_code_from_blob(1);
        if (!vkd_active() && g_filt_code[0] && g_filt_code[1]) {
            filt_cache_store(0, "ps");
            filt_cache_store(1, "gs");
        }
    }
    return 0;
}

static void filt_start_compile(void)
{
    if (g_filt_thread || g_filt_state != 0) return;
    g_filt_thread = CreateThread(NULL, 0, filt_compile_thread, NULL, 0, NULL);
}

static void filt_join(void)
{
    if (!g_filt_thread) return;
    WaitForSingleObject(g_filt_thread, INFINITE);
    CloseHandle(g_filt_thread);
    g_filt_thread = NULL;
}

static void filt_release(void)
{
    int i;
    hwu_release();
    texpack_release();
    for (i = 0; i < 3; i++) g_up_srv[i] = NULL;
    for (i = 0; i < 8; i++)
        if (g_up_cb[i]) { ID3D11Buffer_Release(g_up_cb[i]); g_up_cb[i] = NULL; }
    if (g_up_smp) { ID3D11SamplerState_Release(g_up_smp); g_up_smp = NULL; }
    filt_join();
    for (i = 0; i < 2; i++) {
        if (g_filt_blob[i]) { ID3D10Blob_Release(g_filt_blob[i]); g_filt_blob[i] = NULL; }
        free(g_filt_code[i]);
        g_filt_code[i] = NULL;
        g_filt_size[i] = 0;
    }
    if (g_filt_err) { ID3D10Blob_Release(g_filt_err); g_filt_err = NULL; }
    if (g_ps_filt) { ID3D11PixelShader_Release(g_ps_filt); g_ps_filt = NULL; }
    if (g_gs_filt) { ID3D11GeometryShader_Release(g_gs_filt); g_gs_filt = NULL; }
    if (g_filt_cb) { ID3D11Buffer_Release(g_filt_cb); g_filt_cb = NULL; }
    g_filt_state = 0;
    g_filt_cb_mode = -1;
}

/* Legt die Filter-Variante beim ersten Bedarf an. Rueckgabe 1, wenn der
 * interne Durchgang gefiltert werden soll. */
static int filt_active(void)
{
    D3D11_BUFFER_DESC bd;
    unsigned long long tw;
    const int mode = TF_MODE(&g_state);
    if (mode == HW_TEXFILTER_NONE || g_filt_state < 0) return 0;
    if (g_filt_state == 0) {
        g_filt_state = -1;
        tw = hw_now_us();
        if (!g_filt_thread && !g_filt_code[0]) filt_compile_thread(NULL);
        /* Uebersetzung laeuft noch: bis dahin ungefiltert anzeigen statt
           das Spiel anzuhalten (gemessen ~13 s nach dem Start). */
        if (g_filt_thread && !g_filt_sync &&
            WaitForSingleObject(g_filt_thread, 0) == WAIT_TIMEOUT) {
            g_filt_state = 0;
            return 0;
        }
        filt_join();
        if (FAILED(g_filt_hr) || !g_filt_code[0] || !g_filt_code[1]) {
            fprintf(stderr, "[hw] Texturfilter-Shader: %s\n",
                    g_filt_err ? (char *)ID3D10Blob_GetBufferPointer(g_filt_err) : "?");
            goto fail;
        }
        if (FAILED(ID3D11Device_CreatePixelShader(
                g_dev, g_filt_code[0], g_filt_size[0], NULL, &g_ps_filt)) ||
            FAILED(ID3D11Device_CreateGeometryShader(
                g_dev, g_filt_code[1], g_filt_size[1], NULL, &g_gs_filt)))
            goto fail;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_filt_cb))) goto fail;
        g_filt_state = 1;
        printf("[hw] Texturfilter %s fuer die interne Aufloesung bereit (gewartet %llu ms)\n",
               hw_texture_filter_name(mode), (hw_now_us() - tw) / 1000ull);
    }
    if (g_filt_cb_mode != mode * 16 + g_scale) {
        uint32_t u[4] = { (uint32_t)mode, (uint32_t)g_scale, 0u, 0u };
        ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_filt_cb, 0, NULL,
                                              u, 0, 0);
        g_filt_cb_mode = mode * 16 + g_scale;
    }
    return 1;
fail:
    filt_release();
    g_filt_state = -1;
    printf("[hw] Texturfilter nicht verfuegbar, Anzeige ungefiltert\n");
    return 0;
}

/* Zwischenbild m (-1: zurueck): Vertex-Shader und Anteil des vorigen Bilds. */
static void mid_bind(int m)
{
    int i;
    if (m < 0) {
        ID3D11DeviceContext_IASetInputLayout(g_ctx, g_layout);
        ID3D11DeviceContext_VSSetShader(g_ctx, g_vs, NULL, 0);
        return;
    }
    if (g_mid_cb_n != g_mid_n) {
        for (i = 0; i < g_mid_n; i++) {
            D3D11_BUFFER_DESC bd;
            D3D11_SUBRESOURCE_DATA sd;
            float v[4] = { 0 };
            v[0] = 1.0f - (float)(i + 1) / (float)(g_mid_n + 1);
            memset(&bd, 0, sizeof(bd));
            memset(&sd, 0, sizeof(sd));
            bd.ByteWidth = sizeof(v);
            bd.Usage = D3D11_USAGE_IMMUTABLE;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            sd.pSysMem = v;
            if (g_mid_cb[i]) { ID3D11Buffer_Release(g_mid_cb[i]); g_mid_cb[i] = NULL; }
            if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, &sd, &g_mid_cb[i])))
                g_mid_cb[i] = NULL;
        }
        g_mid_cb_n = g_mid_n;
    }
    ID3D11DeviceContext_IASetInputLayout(g_ctx, g_layout_mid);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs_mid, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(g_ctx, 3, 1, &g_mid_cb[m]);
}

void hw_set_interp(int n)
{
    int i;
    n = n <= 0 ? 0 : n < HW_INTERP_MAX ? 1 : HW_INTERP_MAX;
    hw_lock_enter();
    if (n != g_mid_n) {
        if (g_ready) pend_flush();
        g_mid_n = n;
        for (i = 0; i < HW_SURF_N; i++) surf_mid_free(&g_surf[i]);
        for (i = 0; i < HW_DISP_N; i++) disp_mid_free(&g_disp[i]);
    }
    hw_lock_leave();
}

int hw_interp(void) { return g_scale > 1 ? g_mid_n : 0; }

void *hw_display_mid(void *srv, int j, unsigned long long *serial)
{
    int i;
    for (i = 0; i < HW_DISP_N; i++) {
        HwDisp *d = &g_disp[i];
        if (srv == NULL || (void *)d->srv != srv) continue;
        *serial = d->last_use;
        return j >= 0 && j < d->mid_n ? d->msrv[j] : NULL;
    }
    *serial = 0;
    return NULL;
}

/* Bindungen fuer den nativen (0) bzw. internen (1) Durchgang in pend_flush;
 * ab 2 die Zwischenbilder. */
static void hr_bind(int hires)
{
    if (!hires) {
        ID3D11RenderTargetView *rtv[1] = { g_color_rtv };
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, rtv, g_dsv);
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &g_vp_nat);
        ID3D11DeviceContext_RSSetScissorRects(g_ctx, 1, &g_rc_nat);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 3, 1,
            g_shadow_on ? &g_color_shadow_srv : &g_tex_dummy);
    } else {
        int s = g_scale;
        D3D11_VIEWPORT vp = g_vp_nat;
        D3D11_RECT rc = g_rc_nat;
        ID3D11RenderTargetView *rtv[1] = { hires == 1 ? g_cur_surf->crtv
                                                      : g_cur_surf->mrtv[hires - 2] };
        ID3D11DepthStencilView *dsv = hires == 1 ? g_cur_surf->dsv : g_cur_surf->mdsv[hires - 2];
        vp.TopLeftX *= (float)s; vp.TopLeftY *= (float)s;
        vp.Width *= (float)s; vp.Height *= (float)s;
        rc.left *= s; rc.top *= s; rc.right *= s; rc.bottom *= s;
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, rtv, dsv);
        ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
        ID3D11DeviceContext_RSSetScissorRects(g_ctx, 1, &rc);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 3, 1,
            g_shadow_on ? &g_hr_shadow_srv : &g_tex_dummy);
    }
}

/* Texturfilter: Shader des internen Durchgangs an (1) bzw. zurueck auf den
 * unveraenderten nativen Pixelshader ohne Geometry-Shader (0). */
static void filt_bind(int on)
{
    if (on) {
        ID3D11DeviceContext_GSSetShader(g_ctx, g_gs_filt, NULL, 0);
        ID3D11DeviceContext_GSSetConstantBuffers(g_ctx, 0, 1, &g_cb);
        ID3D11DeviceContext_PSSetShader(g_ctx, g_ps_filt, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 2, 1, &g_filt_cb);
        {
            int i, m = 0;
            for (i = 0; i < 3; i++) if (g_up_srv[i]) m |= 1 << i;
            if (!g_up_cb[m]) {
                D3D11_BUFFER_DESC bd;
                D3D11_SUBRESOURCE_DATA sd;
                uint32_t v[4] = { (uint32_t)m, 0, 0, 0 };
                memset(&bd, 0, sizeof(bd));
                memset(&sd, 0, sizeof(sd));
                bd.ByteWidth = sizeof(v);
                bd.Usage = D3D11_USAGE_IMMUTABLE;
                bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                sd.pSysMem = v;
                if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, &sd, &g_up_cb[m]))) g_up_cb[m] = NULL;
            }
            if (!g_up_smp) {
                D3D11_SAMPLER_DESC sm;
                memset(&sm, 0, sizeof(sm));
                sm.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
                sm.MaxLOD = D3D11_FLOAT32_MAX;
                if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &sm, &g_up_smp))) g_up_smp = NULL;
            }
            ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 4, 1, &g_up_cb[m]);
            if (m) {
                ID3D11DeviceContext_PSSetShaderResources(g_ctx, 5, 3, g_up_srv);
                ID3D11DeviceContext_PSSetSamplers(g_ctx, 0, 1, &g_up_smp);
            }
        }
    } else {
        ID3D11DeviceContext_GSSetShader(g_ctx, NULL, NULL, 0);
        ID3D11DeviceContext_PSSetShader(g_ctx, g_ps, NULL, 0);
    }
}

/* ---- Zugeschnittene Pixelshader der internen Aufloesung ----------------
 * Der allgemeine Shader fragt je Pixel den ganzen PICA-Zustand ab (sechs
 * TEV-Stufen, Wrap-Modi, Texturfilter, bis zu acht Lichter). Bei 10x mit
 * Zwischenbildern sind das hunderte Millionen Pixel je Sekunde. Darum
 * bekommt jeder vorkommende Zustand (SPEC_W Woerter, ohne Farben und andere
 * Zahlenwerte) seine eigene Fassung desselben Quelltexts (Makro HW_SPEC).
 * Uebersetzt wird nebenher mit niedriger Prioritaet, bis dahin zeichnet der
 * allgemeine Shader dasselbe Bild. Bytecode im Plattencache:
 * shadercache\\ps-<hash>\\<zustand>.bin. Nur der interne Durchgang, also nur
 * Anzeige; der native bleibt unveraendert. */
#define SPEC_W 47
#define SPEC_N 4096                  /* Tabelle, Zweierpotenz */
#define SPEC_MAX 3000
#define SPEC_THREADS 2
#define SPEC_WAIT 150u               /* Listen, bis ein Bild noch neu gezeichnet wird */
typedef struct {
    uint32_t w[SPEC_W];
    uint64_t hash;                   /* 0 = frei */
    ID3D11PixelShader *ps;
    volatile LONG state;             /* 0 neu, 1 in Arbeit, 2 fertig, -1 fehlgeschlagen */
    uint32_t first;                  /* g_list_serial beim ersten Auftreten */
} HwSpec;
static HwSpec g_spec[SPEC_N];
static int g_spec_n;
static int g_spec_on = 1;
static HwSpec *g_spec_cur;           /* zuletzt gesuchter Zustand ... */
static unsigned g_spec_serial;       /* ... und wofuer (g_begin_serial, Filter) */
static int g_spec_filt = -1;
static int g_spec_q[SPEC_N];         /* Auftraege (Ring), unter g_spec_cs */
static unsigned g_spec_qr, g_spec_qw;
static CRITICAL_SECTION g_spec_cs;
static HANDLE g_spec_ev, g_spec_thr[SPEC_THREADS];
static volatile LONG g_spec_stop;
static volatile LONG g_spec_built, g_spec_loaded;

/* Mischen der internen Aufloesung in der festen Einheit der Grafikkarte: ohne
 * Momentaufnahme des Ziels und ohne Schichten. Hoechstens eine Stufe neben
 * der PICA-Rundung, darum nie im nativen Durchgang. Nicht dabei: LogicOp,
 * Min/Max (PICA rechnet dort mit Faktoren) und gemischte Konstanten. */
#define HB_N 64
static struct { uint32_t key; ID3D11BlendState *bs; } g_hb[HB_N];
static int g_hb_n;

static void hb_release(void)
{
    int i;
    for (i = 0; i < g_hb_n; i++) if (g_hb[i].bs) ID3D11BlendState_Release(g_hb[i].bs);
    g_hb_n = 0;
}

static int hb_possible(const HwDrawState *st)
{
    uint32_t a = st->blend_src_rgb & 0xFu, b = st->blend_dst_rgb & 0xFu;
    if (!pica_shader_blend(st) || st->blend_eq_rgb >= 3u || st->blend_eq_a >= 3u) return 0;
    return !(((a == 10u || a == 11u) && (b == 12u || b == 13u)) ||
             ((b == 10u || b == 11u) && (a == 12u || a == 13u)));
}

static ID3D11BlendState *hb_state(const HwDrawState *st, float bf[4])
{
    static const D3D11_BLEND rgb[16] = {
        D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
        D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_SRC_ALPHA,
        D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
        D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_BLEND_FACTOR,
        D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_SRC_ALPHA_SAT, D3D11_BLEND_SRC_COLOR };
    static const D3D11_BLEND alp[16] = {
        D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
        D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_SRC_ALPHA,
        D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
        D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_BLEND_FACTOR,
        D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_ONE, D3D11_BLEND_SRC_ALPHA };
    static const D3D11_BLEND_OP op[3] = { D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT,
                                          D3D11_BLEND_OP_REV_SUBTRACT };
    uint32_t a = st->blend_src_rgb & 0xFu, b = st->blend_dst_rgb & 0xFu;
    uint32_t c = st->blend_src_a & 0xFu, d = st->blend_dst_a & 0xFu;
    uint32_t mask = st->color_write_enable ? (st->color_write_mask & 0xFu) : 0u;
    uint32_t key = 1u << 31 | a | b << 4 | c << 8 | d << 12 | st->blend_eq_rgb << 16 |
                   st->blend_eq_a << 18 | mask << 20;
    int i, ca = a == 12u || a == 13u || b == 12u || b == 13u;
    D3D11_BLEND_DESC bl;
    for (i = 0; i < 4; i++)
        bf[i] = (float)((st->blend_const >> (ca ? 24 : 8 * i)) & 0xFFu) / 255.0f;
    for (i = 0; i < g_hb_n; i++) if (g_hb[i].key == key) return g_hb[i].bs;
    if (g_hb_n >= HB_N) return NULL;
    memset(&bl, 0, sizeof(bl));
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = rgb[a];
    bl.RenderTarget[0].DestBlend = rgb[b];
    bl.RenderTarget[0].BlendOp = op[st->blend_eq_rgb];
    bl.RenderTarget[0].SrcBlendAlpha = alp[c];
    bl.RenderTarget[0].DestBlendAlpha = alp[d];
    bl.RenderTarget[0].BlendOpAlpha = op[st->blend_eq_a];
    bl.RenderTarget[0].RenderTargetWriteMask = (UINT8)mask;    /* R,G,B,A = Bit 0..3 */
    g_hb[g_hb_n].key = key;
    if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bl, &g_hb[g_hb_n].bs))) g_hb[g_hb_n].bs = NULL;
    return g_hb[g_hb_n++].bs;
}

/* Bindungen zum zugeschnittenen Shader im Durchgang k >= 1: Tiefe aus den
 * Ecken, Mischen in der festen Einheit (bs). */
static void fz_bind(int k, ID3D11BlendState *bs, const float bf[4])
{
    if (g_fz_ok) {
        const HwDrawState *st = &g_state;
        /* D24 liegt als Gleitkomma mit Skala 2^24 vor (siehe set_constants) */
        float s = st->depth_format == 0u || st->depth_format == 3u ? 1.0f : 16777215.0f / 16777216.0f;
        float v[4] = { st->depth_range * s, st->depth_near * s, 0.0f, 0.0f };
        if (v[0] != g_fz_v[0] || v[1] != g_fz_v[1]) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_fz_cb, 0,
                                                  D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                memcpy(m.pData, v, sizeof(v));
                ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_fz_cb, 0);
                g_fz_v[0] = v[0]; g_fz_v[1] = v[1];
            }
        }
        ID3D11DeviceContext_VSSetShader(g_ctx, g_vs_fz[k >= 2], NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(g_ctx, 5, 1, &g_fz_cb);
        ID3D11DeviceContext_RSSetState(g_ctx, g_rs_fz);
    }
    if (bs) ID3D11DeviceContext_OMSetBlendState(g_ctx, bs, bf, 0xFFFFFFFFu);
}

static void fz_unbind(int blend)
{
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs, NULL, 0);
    ID3D11DeviceContext_RSSetState(g_ctx, g_rs);
    if (blend) ID3D11DeviceContext_OMSetBlendState(g_ctx, g_bs, g_bs_bf, 0xFFFFFFFFu);
}

static void spec_key(uint32_t w[SPEC_W], int filt)
{
    const HwDrawState *st = &g_state;
    int i;
    memset(w, 0, sizeof(uint32_t) * SPEC_W);
    for (i = 0; i < 6; i++) {
        w[i] = st->tev_src[i] & 0x0FFF0FFFu;
        w[6 + i] = st->tev_mod[i] & 0x00777FFFu;
        w[12 + i] = st->tev_ops[i] & 0x000F000Fu;
        w[18 + i] = st->tev_scl[i] & 0x00030003u;
    }
    w[24] = st->tev_buf_in & 0xFF00u;
    for (i = 0; i < 3; i++) {
        const HwTexture *t = &st->tex[i];
        if (!t->enabled || t->type == 5u) continue;
        w[25 + i] = 1u;
        if (g_texbind[i] < 0) continue;
        w[25 + i] |= 2u | (t->wrap_s & 7u) << 4 | (t->wrap_t & 7u) << 8 |
                     (t->filter ? 1u : 0u) << 12 | (t->type & 15u) << 16;
        if (filt)
            w[25 + i] |= (t->mag_linear ? 1u : 0u) << 13 |
                         (uint32_t)tex_alpha_is_opacity(st, i) << 14 |
                         (g_up_srv[i] ? 1u : 0u) << 15;
    }
    if (st->alpha_test) w[28] = 1u | (st->alpha_func & 7u) << 4;
    if (hb_possible(st)) {
        /* mischt die Grafikkarte (hb_state) */
    } else if (pica_shader_blend(st)) {
        w[29] = 1u;
        w[30] = (st->blend_eq_rgb & 7u) | (st->blend_eq_a & 7u) << 4;
        w[31] = (st->blend_src_rgb & 0xFu) | (st->blend_dst_rgb & 0xFu) << 8;
        w[32] = (st->blend_src_a & 0xFu) | (st->blend_dst_a & 0xFu) << 8;
    } else if (pica_logic_active(st)) {
        w[29] = (st->logic_op & 0xFu) << 4;
    }
    if ((st->fog_mode & 7) == 5) w[33] = 5u | (st->fog_flip ? 8u : 0u);
    w[34] = (filt ? 16u | (uint32_t)TF_MODE(st) : 0u) | (g_fz_ok ? 32u : 0u);
    if (g_lcb_last.cfg[3]) {
        w[35] = g_lcb_last.cfg[0];
        w[36] = (g_lcb_last.cfg[2] & 15u) | g_lcb_last.cfg[3] << 8;
        w[37] = g_lcb_last.in[0];
        w[38] = g_lcb_last.in[1];
        for (i = 0; i < (int)g_lcb_last.cfg[3]; i++)
            w[39 + i] = (g_lcb_last.flag[i][0] & 15u) | (g_lcb_last.flag[i][2] & 0x3FFu) << 8;
    }
}

/* Makros SP_* zum Zustand; txt haelt die Werte. */
#define SPEC_DEFS 32
static int spec_defs(const uint32_t w[SPEC_W], D3D_SHADER_MACRO d[SPEC_DEFS], char txt[SPEC_DEFS][512])
{
    static const char *const four[4] = { "SP_SRC", "SP_MOD", "SP_OPS", "SP_SCL" };
    static const char *const wn[3] = { "SP_W0", "SP_W1", "SP_W2" };
    static const char *const tn[3] = { "SP_T0", "SP_T1", "SP_T2" };
    static const char *const bn[3] = { "SP_B0", "SP_B1", "SP_B2" };
    int n = 0, i, j, o;
#define SPD(NAME, ...) do { snprintf(txt[n], 512, __VA_ARGS__); d[n].Name = NAME; d[n].Definition = txt[n]; n++; } while (0)
    SPD("HW_SPEC", "1");
    if (w[34] & 16u) SPD("HW_TEXFILTER", "1");
    if (w[34] & 32u) SPD("HW_FIXZ", "1");
    for (i = 0; i < 4; i++) {
        for (j = 0, o = 0; j < 6; j++)
            o += snprintf(txt[n] + o, (size_t)(512 - o), "%suint4(%uu,0u,0u,0u)", j ? "," : "", w[6 * i + j]);
        d[n].Name = four[i]; d[n].Definition = txt[n]; n++;
    }
    SPD("SP_BUF", "%uu", w[24]);
    for (i = 0; i < 3; i++) {
        uint32_t t = w[25 + i];
        SPD(wn[i], "%uu,%uu", t >> 4 & 7u, t >> 8 & 7u);
        SPD(tn[i], "%uu,%uu,%uu", t & 1u, t >> 12 & 1u, t >> 16 & 15u);
        SPD(bn[i], "%uu,%uu,%uu", t >> 1 & 1u, t >> 13 & 1u, t >> 14 & 1u);
    }
    SPD("SP_AT", "%u.0", w[28] & 1u);
    SPD("SP_AF", "%u.0", w[28] >> 4 & 7u);
    SPD("SP_OM", "%uu,%uu", w[29] & 1u, w[29] >> 4);
    SPD("SP_BLEND", "%uu,%uu,%uu,%uu", w[30] & 7u, w[30] >> 4, w[31], w[32]);
    SPD("SP_FOG", "%uu,%uu", w[33] & 7u, w[33] >> 3);
    SPD("SP_LCFG", "%uu,0u,%uu,%uu", w[35], w[36] & 15u, w[36] >> 8);
    SPD("SP_LIN", "%uu,%uu", w[37], w[38]);
    for (j = 0, o = 0; j < 8; j++)
        o += snprintf(txt[n] + o, (size_t)(512 - o), "%suint2(%uu,%uu)", j ? "," : "",
                      w[39 + j] & 15u, w[39 + j] >> 8);
    d[n].Name = "SP_LFL"; d[n].Definition = txt[n]; n++;
    SPD("SP_FILT", "%uu", w[34] & 15u);
    SPD("SP_UP", "%uu", (w[25] >> 15 & 1u) | (w[26] >> 15 & 1u) << 1 | (w[27] >> 15 & 1u) << 2);
#undef SPD
    d[n].Name = NULL; d[n].Definition = NULL;
    return n;
}

static void spec_path(char *out, size_t n, uint64_t key)
{
    char exe[MAX_PATH], *slash;
    uint64_t h = fnv1a((const unsigned char *)k_hlsl, (uint32_t)strlen(k_hlsl));
    DWORD len = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (len == 0 || len >= sizeof(exe) || (slash = strrchr(exe, '\\')) == NULL) snprintf(exe, sizeof(exe), ".");
    else *slash = '\0';
    snprintf(out, n, "%s\\shadercache", exe);
    CreateDirectoryA(out, NULL);
    snprintf(out, n, "%s\\shadercache\\ps-%016llx", exe, (unsigned long long)h);
    CreateDirectoryA(out, NULL);
    snprintf(out, n, "%s\\shadercache\\ps-%016llx\\%016llx.bin", exe, (unsigned long long)h,
             (unsigned long long)key);
}

/* Aus dem Plattencache oder neu uebersetzen (Arbeitsthread; mit
 * hw_texture_filter_sync der Aufrufer). */
static void spec_build(HwSpec *s)
{
    char p[MAX_PATH + 96], tmp[MAX_PATH + 112];
    unsigned char *code = NULL;
    size_t n = 0;
    ID3DBlob *b = NULL, *err = NULL;
    ID3D11PixelShader *ps = NULL;
    FILE *f;
    spec_path(p, sizeof(p), s->hash);
    f = fopen(p, "rb");
    if (f) {
        long sz = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : 0;
        if (sz > 0 && fseek(f, 0, SEEK_SET) == 0 && (code = (unsigned char *)malloc((size_t)sz)) != NULL &&
            fread(code, 1, (size_t)sz, f) == (size_t)sz) n = (size_t)sz;
        fclose(f);
    }
    if (n && SUCCEEDED(ID3D11Device_CreatePixelShader(g_dev, code, n, NULL, &ps)))
        InterlockedIncrement(&g_spec_loaded);
    else ps = NULL;
    free(code);
    if (!ps && g_pfn_d3d_compile) {
        D3D_SHADER_MACRO d[SPEC_DEFS];
        char (*txt)[512] = (char (*)[512])malloc(SPEC_DEFS * 512u);
        if (txt) {
            spec_defs(s->w, d, txt);
            if (SUCCEEDED(g_pfn_d3d_compile(k_hlsl, strlen(k_hlsl), "pica_spec", d, NULL, "PSMain",
                                            "ps_5_0", 0, 0, &b, &err)) &&
                SUCCEEDED(ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b),
                                                         ID3D10Blob_GetBufferSize(b), NULL, &ps))) {
                InterlockedIncrement(&g_spec_built);
                snprintf(tmp, sizeof(tmp), "%s.%lu.tmp", p, (unsigned long)GetCurrentProcessId());
                f = fopen(tmp, "wb");
                if (f) {
                    size_t sz = ID3D10Blob_GetBufferSize(b);
                    int ok = fwrite(ID3D10Blob_GetBufferPointer(b), 1, sz, f) == sz;
                    ok = fclose(f) == 0 && ok;
                    if (!ok || !MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
                }
            } else {
                ps = NULL;
                fprintf(stderr, "[hw] Zugeschnittener Shader %016llx: %s\n", (unsigned long long)s->hash,
                        err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?");
            }
            if (b) ID3D10Blob_Release(b);
            if (err) ID3D10Blob_Release(err);
            free(txt);
        }
    }
    s->ps = ps;
    InterlockedExchange(&s->state, ps ? 2 : -1);
}

static DWORD WINAPI spec_thread(LPVOID arg)
{
    (void)arg;
    while (!g_spec_stop) {
        int i = -1;
        EnterCriticalSection(&g_spec_cs);
        if (g_spec_qr != g_spec_qw) i = g_spec_q[g_spec_qr++ % SPEC_N];
        LeaveCriticalSection(&g_spec_cs);
        if (i >= 0) spec_build(&g_spec[i]);
        else WaitForSingleObject(g_spec_ev, INFINITE);
    }
    SetEvent(g_spec_ev);             /* naechsten Thread wecken */
    return 0;
}

static void spec_queue(HwSpec *s)
{
    int i;
    s->state = 1;
    if (vkd_active()) {
        /* Nur die Werte ablegen; uebersetzt wird die Pipeline (vkd_ready). */
        s->ps = NULL;
        vkd_create_spec(g_dev, s->w, (s->w[34] & 16u) != 0u, (s->w[34] & 32u) != 0u, &s->ps);
        s->state = s->ps ? 2 : -1;
        if (s->ps) InterlockedIncrement(&g_spec_built);
        return;
    }
    if (g_filt_sync) { spec_build(s); return; }
    if (!g_spec_ev) {
        InitializeCriticalSection(&g_spec_cs);
        g_spec_stop = 0;
        g_spec_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        for (i = 0; i < SPEC_THREADS; i++) {
            g_spec_thr[i] = CreateThread(NULL, 0, spec_thread, NULL, 0, NULL);
            if (g_spec_thr[i]) SetThreadPriority(g_spec_thr[i], THREAD_PRIORITY_BELOW_NORMAL);
        }
    }
    EnterCriticalSection(&g_spec_cs);
    g_spec_q[g_spec_qw++ % SPEC_N] = (int)(s - g_spec);
    LeaveCriticalSection(&g_spec_cs);
    SetEvent(g_spec_ev);
}

static void spec_release(void)
{
    int i;
    if (g_spec_ev) {
        InterlockedExchange(&g_spec_stop, 1);
        SetEvent(g_spec_ev);
        for (i = 0; i < SPEC_THREADS; i++)
            if (g_spec_thr[i]) {
                WaitForSingleObject(g_spec_thr[i], INFINITE);
                CloseHandle(g_spec_thr[i]);
                g_spec_thr[i] = NULL;
            }
        CloseHandle(g_spec_ev);
        g_spec_ev = NULL;
        DeleteCriticalSection(&g_spec_cs);
    }
    for (i = 0; i < SPEC_N; i++)
        if (g_spec[i].ps) ID3D11PixelShader_Release(g_spec[i].ps);
    memset(g_spec, 0, sizeof(g_spec));
    g_spec_n = 0;
    g_spec_qr = g_spec_qw = 0;
    g_spec_cur = NULL;
    g_spec_filt = -1;
}

/* Shader zum Zustand des Batches oder NULL (noch nicht fertig, aus). */
static ID3D11PixelShader *spec_get(int filt)
{
    HwSpec *s;
    if (!g_spec_on) return NULL;
    if (g_spec_cur == NULL || g_spec_serial != g_begin_serial || g_spec_filt != filt) {
        uint32_t w[SPEC_W], i;
        uint64_t h;
        spec_key(w, filt);
        h = fnv1a((const unsigned char *)w, sizeof(w));
        if (h == 0u) h = 1u;
        for (i = (uint32_t)h & (SPEC_N - 1u); g_spec[i].hash != 0u; i = (i + 1u) & (SPEC_N - 1u))
            if (g_spec[i].hash == h && memcmp(g_spec[i].w, w, sizeof(w)) == 0) break;
        s = &g_spec[i];
        if (s->hash == 0u) {
            if (g_spec_n >= SPEC_MAX) return NULL;
            g_spec_n++;
            memcpy(s->w, w, sizeof(w));
            s->hash = h;
            s->first = g_list_serial;
        }
        g_spec_cur = s;
        g_spec_serial = g_begin_serial;
        g_spec_filt = filt;
    }
    s = g_spec_cur;
    if (s->state == 0) {
        /* Eine Textur ohne neu gezeichnete Fassung bekommt sie meist gleich;
           die Zwischenform lohnt das Uebersetzen nur, wenn sie bleibt. */
        int i, wait = 0;
        if (filt && TF_REDRAW(TF_MODE(&g_state)))
            for (i = 0; i < 3; i++) wait |= (s->w[25 + i] & 0x8002u) == 2u;
        if (!wait || g_list_serial - s->first >= SPEC_WAIT) spec_queue(s);
    }
    return s->state == 2 ? s->ps : NULL;
}

void hw_set_specialized(int on)
{
    hw_lock_enter();
    if (g_ready) pend_flush();
    g_spec_on = on != 0;
    hw_lock_leave();
}

void hw_specialized_stats(int *states, int *built, int *loaded)
{
    *states = g_spec_n;
    *built = (int)g_spec_built;
    *loaded = (int)g_spec_loaded;
}

static int hr_active(void)
{
    if (g_scale > 1 && g_cur_surf != NULL && !g_cur_surf->shown) {
        g_cur_surf->hr_skipped = 1;
        return 0;
    }
    return g_scale > 1 && g_cur_surf != NULL && g_cur_surf->crtv != NULL &&
           g_cur_surf->dsv != NULL && g_hr_shadow != NULL;
}

/* PICA-Farbzielformat (0x117) -> DisplayTransfer-/Framebuffer-Format. */
static uint32_t cb_to_fb_fmt(uint32_t f)
{
    static const uint32_t m[5] = { 0u, 1u, 3u, 2u, 4u };
    return f < 5u ? m[f] : 0xFFu;
}

static uint32_t fb_fmt_bpp(uint32_t f)
{
    switch (f & 7u) {
    case 0: return 4u;
    case 1: return 3u;
    case 2: case 3: case 4: return 2u;
    default: return 0u;
    }
}

static void aa_run(HwSurf *sf);

static void disp_invalidate_range(const unsigned char *dst, uint32_t extent)
{
    int i;
    for (i = 0; i < HW_DISP_N; i++) {
        HwDisp *d = &g_disp[i];
        if (!d->valid) continue;
        if (dst < d->dst + d->len && d->dst < dst + extent) d->valid = 0;
    }
}

void hw_display_transfer(const unsigned char *src, const unsigned char *dst,
                         uint32_t in_size, uint32_t out_size, uint32_t flags,
                         uint32_t extent)
{
    const uint32_t in_w = in_size & 0xFFFFu, in_h = (in_size >> 16) & 0xFFFFu;
    const uint32_t out_w = out_size & 0xFFFFu, out_h = (out_size >> 16) & 0xFFFFu;
    const uint32_t in_fmt = (flags >> 8) & 7u, out_fmt = (flags >> 12) & 7u;
    const uint32_t scaling = (flags >> 24) & 3u;
    uint32_t hs, vs, ow, oh, len, u[8];
    HwSurf *sf = NULL;
    HwDisp *d = NULL;
    int i, s = g_scale;

    hw_lock_enter();
    if (!g_ready || !g_dt_ps) goto out;
    disp_invalidate_range(dst, extent ? extent : 1u);
    /* Nur der gekachelte -> lineare Standardfall (Bildschirmausgabe). */
    if ((flags & 2u) || (flags & 0x20u) || ((flags & 1u) && (flags & 4u)) ||
        scaling > 2u || fb_fmt_bpp(out_fmt) == 0u || in_w == 0u || in_h == 0u)
        goto cpu;
    hs = scaling != 0u ? 1u : 0u;
    vs = scaling == 2u ? 1u : 0u;
    ow = out_w >> hs;
    oh = out_h >> vs;
    if (ow == 0u || oh == 0u || out_w > in_w || out_h > in_h) goto cpu;
    for (i = 0; i < HW_SURF_N; i++) {
        HwSurf *t = &g_surf[i];
        if (!t->valid || t->color_mem != src) continue;
        if (t->w != (int)in_w || t->h != (int)in_h || cb_to_fb_fmt(t->color_fmt) != in_fmt)
            continue;
        if (sf == NULL || t->last_use > sf->last_use) sf = t;
    }
    if (sf == NULL) goto cpu;
    if (!sf->shown) {
        /* erstes Mal Bildschirmquelle: ab jetzt Oberflaeche pflegen (bei
           Skala > 1 intern mitrendern) */
        sf->shown = 1;
        goto cpu;
    }
    if (!sf->cvalid) goto cpu;
    /* Steht das Ergebnis der Oberflaeche noch aus (cpend lebt), sind die
       Gastbytes geschuetzt und unveraendert, Oberflaeche und Ergebnis gleich:
       kein Hash (er wuerde die Bytes anfordern). */
    if (!(sf->cpend != 0ull && pub_live(sf->cpend))) {
        pub_access_l(src, sf->clen, 0, "transfer");
        if (fnv1a(gv(src), sf->clen) != sf->chash) goto cpu;
    }
    len = ow * oh * fb_fmt_bpp(out_fmt);
    for (i = 0; i < HW_DISP_N; i++)
        if (g_disp[i].tex && g_disp[i].dst == dst) { d = &g_disp[i]; break; }
    if (d == NULL) {
        d = &g_disp[0];
        for (i = 0; i < HW_DISP_N; i++) {
            if (!g_disp[i].tex) { d = &g_disp[i]; break; }
            if (g_disp[i].last_use < d->last_use) d = &g_disp[i];
        }
    }
    if (!d->tex || d->tw != (int)ow * s || d->th != (int)oh * s) {
        disp_free(d);
        if (!tex_rt_srv((int)ow * s, (int)oh * s, &d->tex, &d->rtv, &d->srv)) {
            disp_free(d);
            goto cpu;
        }
        d->tw = (int)ow * s;
        d->th = (int)oh * s;
    }
    pend_flush();
    if (sf->aa_3d) aa_run(sf);              /* Bild ohne flache Anzeigen */
    u[0] = (uint32_t)s; u[1] = hs; u[2] = vs; u[3] = flags & 1u;
    u[4] = in_fmt; u[5] = out_fmt; u[6] = oh * (uint32_t)s; u[7] = in_h * (uint32_t)s;
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &d->rtv, NULL);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &sf->csrv);
    util_pass(d->tw, d->th, g_dt_ps, u);
    if (d->mid_n != sf->mid_n) disp_mid_free(d);
    for (i = 0; i < sf->mid_n; i++) {
        if (!d->mrtv[i] && !tex_rt_srv(d->tw, d->th, &d->mtex[i], &d->mrtv[i], &d->msrv[i])) {
            disp_mid_free(d);
            break;
        }
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &d->mrtv[i], NULL);
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &sf->msrv[i]);
        util_pass(d->tw, d->th, g_dt_ps, u);
        d->mid_n = i + 1;
    }
    util_unbind();
    d->dst = dst;
    d->len = len;
    d->fmt = out_fmt;
    d->ow = ow;
    d->oh = oh;
    d->pub = 0;
    /* Verzoegerter Transfer (hw_display_transfer_defer) in dieses Ziel: die
       Flaeche gilt, solange er aussteht; den Hash bildet pub_post. */
    d->pub = pub_transfer_at(dst);
    if (d->pub == 0ull) {
        pub_access_l(dst, len, 2, "transfer_ziel");
        d->hash = fnv1a(gv(dst), len);
    }
    d->valid = 1;
    d->last_use = ++g_surf_clock;
    g_disp_gpu++;
    goto out;
cpu:
    g_disp_cpu++;
out:
    hw_lock_leave();
}

/* Anzeigeflaeche zum Framebuffer ptr (Spaltenabstand stride, GSP-Format),
 * nur wenn die Gastbytes noch dem Stand nach dem GPU-Transfer entsprechen.
 * Aufrufer haelt hw_lock(). */
void *hw_display_lookup(const unsigned char *ptr, uint32_t stride, uint32_t fmt,
                        int columns, int rows, int *tex_w, int *tex_h)
{
    int i;
    uint32_t bpp = fb_fmt_bpp(fmt);
    if (!g_ready || bpp == 0u || ptr == NULL) return NULL;
    if (stride != 0u && stride != (uint32_t)rows * bpp) return NULL;
    for (i = 0; i < HW_DISP_N; i++) {
        HwDisp *d = &g_disp[i];
        if (!d->valid || d->dst != ptr || d->fmt != (fmt & 7u)) continue;
        if (d->ow != (uint32_t)rows || d->oh < (uint32_t)columns) continue;
        /* Verzoegerter Transfer noch ausstehend: Gastbytes unveraendert
           (geschuetzt), die Flaeche gehoert zu ihm. */
        if (!(d->pub != 0ull && pub_live(d->pub))) {
            pub_access_l(ptr, d->len, 0, "anzeige");
            if (fnv1a(gv(ptr), d->len) != d->hash) return NULL;
        }
        if (tex_w) *tex_w = d->tw;
        if (tex_h) *tex_h = d->th;
        return d->srv;
    }
    return NULL;
}

int hw_display_pending(const unsigned char *ptr, uint32_t stride, uint32_t fmt,
                       int columns, int rows)
{
    int i, r = 0;
    uint32_t bpp = fb_fmt_bpp(fmt);
    if (!g_hw_cs_init || bpp == 0u || ptr == NULL) return 0;
    if (stride != 0u && stride != (uint32_t)rows * bpp) return 0;
    hw_lock_enter();
    for (i = 0; g_ready && i < HW_DISP_N; i++) {
        HwDisp *d = &g_disp[i];
        if (!d->valid || d->dst != ptr || d->fmt != (fmt & 7u)) continue;
        if (d->ow != (uint32_t)rows || d->oh < (uint32_t)columns) continue;
        r = d->pub != 0ull && pub_live(d->pub);
        break;
    }
    hw_lock_leave();
    return r;
}

void hw_display_stats(unsigned long long *gpu, unsigned long long *cpu)
{
    if (gpu) *gpu = g_disp_gpu;
    if (cpu) *cpu = g_disp_cpu;
}

void hw_lock(void) { hw_lock_enter(); }
void hw_unlock(void) { hw_lock_leave(); }
void *hw_d3d_device(void) { return g_dev; }
void *hw_d3d_context(void) { return g_ctx; }
int hw_scale(void) { return g_scale; }

void hw_diag_waits(unsigned long long *lock_us, unsigned long long *readback_us)
{
    *lock_us = (unsigned long long)g_lock_wait_us;
    *readback_us = g_dg_wait_us;
}

void hw_set_scale(int s)
{
    if (s < 1) s = 1;
    if (s > HW_SCALE_MAX) s = HW_SCALE_MAX;
    hw_lock_enter();
    if (s != g_scale) {
        if (g_ready) {
            hw_sync_guest();
            surf_release_all();
            /* Bindeflags der Ziele haengen an der Skala */
            release_targets();
            shadow_invalidate();
            tgt_release_all();
        }
        g_scale = s;
    }
    hw_lock_leave();
}

static void set_filter(int *cur, int mode)
{
    if (mode < HW_TEXFILTER_NONE || mode > HW_TEXFILTER_SOFT) mode = HW_TEXFILTER_NONE;
    hw_lock_enter();
    if (mode != *cur) {
        /* laufenden Batch noch mit dem alten Filter zeichnen */
        if (g_ready) pend_flush();
        *cur = mode;
        g_batch_ok = 0;                 /* Texturen fuer den neuen Filter binden */
        g_spec_cur = NULL;
    }
    /* nur bei interner Aufloesung gebraucht: dann sofort im Hintergrund
       uebersetzen */
    if (mode != HW_TEXFILTER_NONE && g_scale > 1 && g_ready) filt_start_compile();
    hw_lock_leave();
}

void hw_set_texture_filter(int mode) { set_filter(&g_texfilter, mode); }
int hw_texture_filter(void) { return g_texfilter; }
void hw_set_texture_filter_3d(int mode) { set_filter(&g_texfilter3, mode); }
int hw_texture_filter_3d(void) { return g_texfilter3; }

void hw_texture_filter_sync(int on) { g_filt_sync = on != 0; texpack_sync(on); }

void hw_set_texture_pack(int on)
{
    hw_lock_enter();
    if (on != texpack_on()) {
        if (g_ready) pend_flush();
        texpack_enable(on);
        g_batch_ok = 0;
        g_spec_cur = NULL;
    }
    if (texpack_on() && g_scale > 1 && g_ready) filt_start_compile();
    hw_lock_leave();
}

int hw_texture_filter_parse(const char *name)
{
    if (name == NULL) return -1;
    if (_stricmp(name, "none") == 0) return HW_TEXFILTER_NONE;
    if (_stricmp(name, "linear") == 0) return HW_TEXFILTER_LINEAR;
    if (_stricmp(name, "xbrz") == 0) return HW_TEXFILTER_XBRZ;
    if (_stricmp(name, "sharp") == 0) return HW_TEXFILTER_SHARP;
    if (_stricmp(name, "net") == 0) return HW_TEXFILTER_NET;
    if (_stricmp(name, "soft") == 0) return HW_TEXFILTER_SOFT;
    return -1;
}

const char *hw_texture_filter_name(int mode)
{
    switch (mode) {
    case HW_TEXFILTER_LINEAR: return "linear";
    case HW_TEXFILTER_XBRZ: return "xbrz";
    case HW_TEXFILTER_SHARP: return "sharp";
    case HW_TEXFILTER_NET: return "net";
    case HW_TEXFILTER_SOFT: return "soft";
    default: return "none";
    }
}

int hw_surface_read(const unsigned char *color_mem, unsigned char *out, int cap,
                    int *w, int *h)
{
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE map;
    ID3D11Texture2D *st = NULL;
    HwSurf *sf = NULL;
    int i, y, ok = 0;
    hw_lock_enter();
    if (!g_ready) goto out;
    pend_flush();
    for (i = 0; i < HW_SURF_N; i++)
        if (g_surf[i].valid && g_surf[i].color_mem == color_mem && g_surf[i].ctex &&
            (sf == NULL || g_surf[i].last_use > sf->last_use))
            sf = &g_surf[i];
    if (sf == NULL) goto out;
    ID3D11Texture2D_GetDesc(sf->ctex, &td);
    if ((long long)td.Width * td.Height * 4 > cap) goto out;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &st))) goto out;
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)st, (ID3D11Resource *)sf->ctex);
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ,
                                          0, &map))) {
        for (y = 0; y < (int)td.Height; y++)
            memcpy(out + (size_t)y * td.Width * 4u,
                   (const unsigned char *)map.pData + (size_t)y * map.RowPitch,
                   (size_t)td.Width * 4u);
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)st, 0);
        if (w) *w = (int)td.Width;
        if (h) *h = (int)td.Height;
        ok = 1;
    }
    ID3D11Texture2D_Release(st);
out:
    hw_lock_leave();
    return ok;
}

/* ---- Kantenglaettung ----------------------------------------------------
 * Ein Durchgang je Bild ueber das raeumlich Gezeichnete, unmittelbar bevor
 * das Spiel seine flachen Anzeigen (Schrift, Symbole) darueberlegt; die
 * bleiben dadurch unberuehrt. Raeumlich = perspektivisch mit Tiefentest,
 * flach = ohne Tiefentest und alle Ecken mit gleichem w. Nur interne
 * Aufloesung, also nur Anzeige. */
static void aa_run(HwSurf *sf)
{
    ID3D11CommandList *cl = NULL;
    D3D11_VIEWPORT vp;
    int m;
    sf->aa_3d = 0;
    if (!g_aa || !g_aa_ps || !g_aa_dc || !g_aa_smp || !g_hr_shadow || !g_hr_shadow_srv ||
        g_hr_shadow_w != sf->w * g_scale || g_hr_shadow_h != sf->h * g_scale ||
        sf->aa_x1 <= sf->aa_x0 || sf->aa_y1 <= sf->aa_y0) return;
    memset(&vp, 0, sizeof(vp));
    vp.TopLeftX = (float)(sf->aa_x0 * g_scale);
    vp.TopLeftY = (float)(sf->aa_y0 * g_scale);
    vp.Width = (float)((sf->aa_x1 - sf->aa_x0) * g_scale);
    vp.Height = (float)((sf->aa_y1 - sf->aa_y0) * g_scale);
    vp.MaxDepth = 1.0f;
    for (m = -1; m < sf->mid_n; m++) {
        ID3D11ShaderResourceView *none = NULL;
        ID3D11DeviceContext_CopyResource(g_aa_dc, (ID3D11Resource *)g_hr_shadow,
                                         (ID3D11Resource *)(m < 0 ? sf->ctex : sf->mctex[m]));
        ID3D11DeviceContext_OMSetRenderTargets(g_aa_dc, 1, m < 0 ? &sf->crtv : &sf->mrtv[m], NULL);
        ID3D11DeviceContext_RSSetViewports(g_aa_dc, 1, &vp);
        ID3D11DeviceContext_RSSetState(g_aa_dc, g_rs_util);
        ID3D11DeviceContext_IASetPrimitiveTopology(g_aa_dc, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(g_aa_dc, g_fs_vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(g_aa_dc, g_aa_ps, NULL, 0);
        ID3D11DeviceContext_PSSetSamplers(g_aa_dc, 0, 1, &g_aa_smp);
        ID3D11DeviceContext_PSSetShaderResources(g_aa_dc, 0, 1, &g_hr_shadow_srv);
        ID3D11DeviceContext_OMSetBlendState(g_aa_dc, g_bs_util, NULL, 0xFFFFFFFFu);
        ID3D11DeviceContext_Draw(g_aa_dc, 3, 0);
        ID3D11DeviceContext_PSSetShaderResources(g_aa_dc, 0, 1, &none);
    }
    if (SUCCEEDED(ID3D11DeviceContext_FinishCommandList(g_aa_dc, FALSE, &cl)) && cl) {
        ID3D11DeviceContext_ExecuteCommandList(g_ctx, cl, TRUE);
        ID3D11CommandList_Release(cl);
    }
}

/* Vor jedem Batch in interner Aufloesung (v, n: seine Ecken). */
static void aa_batch(HwSurf *sf, const HwVertex *v, UINT n)
{
    UINT i;
    int flat = 1, x0, y0, x1, y1;
    if (n == 0u || !g_aa) return;
    for (i = 1; i < n && flat; i++) flat = v[i].pos[3] == v[0].pos[3];
    if (flat) {
        if (sf->aa_3d && !g_state.depth_test) aa_run(sf);
        return;
    }
    if (!g_state.depth_test) return;
    x0 = (int)floorf(g_vp_nat.TopLeftX); x1 = (int)ceilf(g_vp_nat.TopLeftX + g_vp_nat.Width);
    y0 = (int)floorf(g_vp_nat.TopLeftY); y1 = (int)ceilf(g_vp_nat.TopLeftY + g_vp_nat.Height);
    if (x0 < g_rc_nat.left) x0 = g_rc_nat.left;
    if (y0 < g_rc_nat.top) y0 = g_rc_nat.top;
    if (x1 > g_rc_nat.right) x1 = g_rc_nat.right;
    if (y1 > g_rc_nat.bottom) y1 = g_rc_nat.bottom;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > sf->w) x1 = sf->w;
    if (y1 > sf->h) y1 = sf->h;
    if (x1 <= x0 || y1 <= y0) return;
    if (!sf->aa_3d) {
        sf->aa_3d = 1;
        sf->aa_x0 = x0; sf->aa_y0 = y0; sf->aa_x1 = x1; sf->aa_y1 = y1;
        return;
    }
    if (x0 < sf->aa_x0) sf->aa_x0 = x0;
    if (y0 < sf->aa_y0) sf->aa_y0 = y0;
    if (x1 > sf->aa_x1) sf->aa_x1 = x1;
    if (y1 > sf->aa_y1) sf->aa_y1 = y1;
}

void hw_set_antialias(int on)
{
    hw_lock_enter();
    if (g_ready) pend_flush();
    g_aa = on != 0;
    hw_lock_leave();
}

int hw_antialias(void) { return g_aa; }

/* Gesammelte Dreiecke mit einem Draw zeichnen (Ringpuffer: anhaengen mit
 * NO_OVERWRITE, bei vollem Puffer DISCARD und von vorn). */
static void pend_flush(void)
{
    D3D11_MAPPED_SUBRESOURCE map;
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    UINT stride = sizeof(HwVertex), offset = 0;
    UINT n = (UINT)g_pend_n;
    const HwVertex *src = g_pend;
    int hires, k, nl, layered;
    ID3D11PixelShader *spec;
    ID3D11BlendState *hb = NULL;
    float hbf[4];
    ID3D11PixelShader *spec0;
    ID3D11BlendState *hb0;
    UINT base, no, nx = (UINT)g_midx_n;

    g_midx_n = 0;

    nl = g_lay_n;
    g_lay_n = 0;
    if (n == 0u && g_midx_n == 0) return;
    g_pend_n = 0;
    if (!g_ready || g_vb == NULL) {
        g_midx_n = 0;
        if (++g_cov_id == 0u) {
            if (g_cov) memset(g_cov, 0, sizeof(uint16_t) * (size_t)g_cov_w * (size_t)g_cov_h);
            g_cov_id = 1;
        }
        return;
    }
    /* Schichten (siehe oben): Dreiecke stabil nach Schicht sortieren;
       danach ist g_lay_cnt[l] das Ende von Schicht l (in Dreiecken). */
    layered = g_cov_track && nl >= 1;
    if (layered && nl > 1) {
        int ntri = (int)n / 3, t;
        memset(g_lay_cnt, 0, sizeof(int) * (size_t)(nl + 2));
        for (t = 0; t < ntri; t++) g_lay_cnt[g_tri_lay[t]]++;
        for (k = 1; k <= nl; k++) g_lay_cnt[k] += g_lay_cnt[k - 1];
        /* g_lay_cnt[l] = Ende von l; Schreibzeiger = Anfang = Ende von l-1 */
        for (k = nl; k >= 1; k--) g_lay_cnt[k] = g_lay_cnt[k - 1];
        for (t = 0; t < ntri; t++)
            memcpy(g_pend_sorted + 3 * g_lay_cnt[g_tri_lay[t]]++, g_pend + 3 * t,
                   sizeof(HwVertex) * 3u);
        src = g_pend_sorted;
    }
    /* Mischt die Grafikkarte selbst (hb_state), braucht der interne Durchgang
       die urspruengliche Reihenfolge: zweite Fassung hinter den anderen. */
    no = src != g_pend && hr_active() && hb_possible(&g_state) ? n : 0u;
    if (g_vb_pos + n + nx + no > (UINT)HW_VB_CAP) {
        mode = D3D11_MAP_WRITE_DISCARD;
        g_vb_pos = 0;
    }
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_vb, 0, mode, 0, &map)))
        return;
    memcpy((HwVertex *)map.pData + g_vb_pos, src, sizeof(HwVertex) * (size_t)n);
    if (nx) memcpy((HwVertex *)map.pData + g_vb_pos + n, g_midx, sizeof(HwVertex) * (size_t)nx);
    if (no) memcpy((HwVertex *)map.pData + g_vb_pos + n + nx, g_pend, sizeof(HwVertex) * (size_t)no);
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_vb, 0);
    ID3D11DeviceContext_IASetVertexBuffers(g_ctx, 0, 1, &g_vb, &stride, &offset);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    hires = hr_active();
    if (hires) aa_batch(g_cur_surf, src, n);
    base = g_vb_pos;
    if (!layered) nl = 1;
    spec = spec0 = NULL;
    hb0 = NULL;
    /* Erst alle Schichten nativ, dann (M17) alle in interner Aufloesung:
       die beiden Ziele sind unabhaengig, je Ziel bleibt die Reihenfolge.
       Die Ueberschneidungspruefung laeuft nativ; die Momentaufnahme des
       skalierten Rechtecks folgt denselben Schichten. */
    for (k = 0; k < (hires ? 2 + g_cur_surf->mid_n : 1); k++) {
        UINT sc = (k >= 1) ? (UINT)g_scale : 1u;
        int filt = (k >= 1) && filt_active();
        int l;
        if (hires) hr_bind(k);
        if (k >= 2) mid_bind(k - 2);
        if (filt) filt_bind(1);
        if (k == 1) {
            spec = spec_get(filt);
            if (spec && hb_possible(&g_state) && !(hb = hb_state(&g_state, hbf))) spec = NULL;
            spec0 = spec;
            hb0 = hb;
        }
        if (k >= 2) { spec = spec0; hb = hb0; }
        if (k >= 1 && spec) {
            ID3D11DeviceContext_PSSetShader(g_ctx, spec, NULL, 0);
            fz_bind(k, hb, hbf);
            if (vkd_active() && !vkd_ready(g_ctx, g_filt_sync)) {
                /* Pipeline noch in Arbeit: solange der allgemeine Shader */
                fz_unbind(hb != NULL);
                spec = NULL;
                hb = NULL;
                if (k >= 2) mid_bind(k - 2);
                ID3D11DeviceContext_PSSetShader(g_ctx, filt ? g_ps_filt : g_ps, NULL, 0);
            }
        }
        if (filt && !spec && vkd_active() && !g_filt_sync && !vkd_ready(g_ctx, 0)) {
            /* auch der allgemeine Filter-Shader ist noch in Arbeit: ungefiltert */
            filt_bind(0);
            filt = 0;
        }
        for (l = 1; l <= (k >= 1 && hb ? 1 : nl); l++) {
            UINT v0 = 0, vn = n;
            if (layered && nl > 1 && !(k >= 1 && hb)) {
                /* nach der Sortierung: g_lay_cnt[l] = Ende von Schicht l */
                v0 = 3u * (UINT)(l == 1 ? 0 : g_lay_cnt[l - 1]);
                vn = 3u * (UINT)g_lay_cnt[l] - v0;
            }
            if (vn == 0u) continue;
            /* Momentaufnahme nur des Rechtecks der Schicht (der Shader
               liest tshadow ausschliesslich an der eigenen Pixelposition). */
            const int rx0 = k ? g_lay_hr[l][0] : g_lay_x0[l], ry0 = k ? g_lay_hr[l][1] : g_lay_y0[l];
            const int rx1 = k ? g_lay_hr[l][2] : g_lay_x1[l], ry1 = k ? g_lay_hr[l][3] : g_lay_y1[l];
            if (layered && !(k >= 1 && hb) && rx1 >= rx0 && ry1 >= ry0) {
                ID3D11Texture2D *sh = (k >= 1) ? g_hr_shadow : g_color_shadow;
                ID3D11Texture2D *rt = k == 0 ? g_color_tex : k == 1 ? g_cur_surf->ctex
                                             : g_cur_surf->mctex[k - 2];
                if (sh && rt) {
                    D3D11_BOX box;
                    box.left = (UINT)rx0 * sc;
                    box.right = ((UINT)rx1 + 1u) * sc;
                    box.top = (UINT)ry0 * sc;
                    box.bottom = ((UINT)ry1 + 1u) * sc;
                    box.front = 0; box.back = 1;
                    ID3D11DeviceContext_CopySubresourceRegion(g_ctx, (ID3D11Resource *)sh,
                                                              0, box.left, box.top, 0,
                                                              (ID3D11Resource *)rt, 0, &box);
                }
            }
            if (k >= 1 && hb && no) v0 = n + nx;
            ID3D11DeviceContext_Draw(g_ctx, vn, base + v0);
            if (k == 0) g_batches++;
        }
        if (k >= 2 && nx) {
            if (g_shadow_on && !hb)
                ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g_hr_shadow,
                                                 (ID3D11Resource *)g_cur_surf->mctex[k - 2]);
            ID3D11DeviceContext_Draw(g_ctx, nx, base + n);
        }
        if (filt) filt_bind(0);
        else if (k >= 1 && spec) ID3D11DeviceContext_PSSetShader(g_ctx, g_ps, NULL, 0);
        if (k >= 2) mid_bind(-1);
        if (k >= 1 && spec) fz_unbind(hb != NULL);
    }
    g_vb_pos += n + nx + no;
    /* Befehle frueh an die GPU uebergeben: sonst sammelt der Treiber die
       Draws der ganzen Kommandoliste und die GPU beginnt erst beim Map des
       Rueckschreibens (hw_flush_to_guest wartete dann die volle GPU-Zeit
       der Liste ab). Reine Uebergabe, keine Aenderung der Ergebnisse. */
    g_submit_cnt += (unsigned)nl;
    if (g_submit_cnt >= HW_SUBMIT_BATCHES) {
        g_submit_cnt = 0;
        ID3D11DeviceContext_Flush(g_ctx);
        g_submits++;
    }
    /* Neuer Batch: Abdeckung zuruecksetzen (Id weiterzaehlen). */
    if (++g_cov_id == 0u) {
        if (g_cov) memset(g_cov, 0, sizeof(uint16_t) * (size_t)g_cov_w * (size_t)g_cov_h);
        g_cov_id = 1;
    }
}

/* Dreieck nach D3D11-Rasterregeln: Perspektivdivision und Viewport in
   float32, Einrasten auf 1/256 Pixel (16.8-Festkomma, round-to-nearest-
   even), Abtastung in der Pixelmitte, Top-Left-Regel (Y nach unten).
   Ein Pixel (px,py) ist abgedeckt, wenn fuer alle drei Kanten
   e = ex*(sy-y) - ey*(sx-x) > 0 gilt (= 0 nur auf Top-Left-Kanten), mit
   sx = 256*px+128, sy = 256*py+128. */
typedef struct {
    long long x[3], y[3], ex[3], ey[3];
    int tl[3];
    int x0, x1, y0, y1;     /* Pixel-Rechteck, auf das Ziel beschnitten */
} CovTri;

static long long cov_fdiv(long long a, long long b)   /* floor(a/b), b > 0 */
{
    long long q = a / b;
    if ((a % b) != 0 && a < 0) q--;
    return q;
}

static int cov_setup(CovTri *c, const HwVertex *t, float half_w, float half_h,
                     int corner_x, int corner_y, int w, int h)
{
    long long area, minx, maxx, miny, maxy;
    int i;
    for (i = 0; i < 3; i++) {
        float iw = 1.0f / t[i].pos[3];
        float fx = (t[i].pos[0] * iw + 1.0f) * half_w + (float)corner_x;
        float fy = (t[i].pos[1] * iw + 1.0f) * half_h + (float)corner_y;
        c->x[i] = llrint((double)fx * 256.0);
        c->y[i] = llrint((double)fy * 256.0);
    }
    area = (c->x[1] - c->x[0]) * (c->y[2] - c->y[0]) -
           (c->x[2] - c->x[0]) * (c->y[1] - c->y[0]);
    if (area == 0) return 0;                    /* D3D zeichnet nichts */
    if (area < 0) {                             /* Innenseite: E > 0 */
        long long tx = c->x[1], ty = c->y[1];
        c->x[1] = c->x[2]; c->y[1] = c->y[2];
        c->x[2] = tx; c->y[2] = ty;
    }
    for (i = 0; i < 3; i++) {
        int j = (i + 1) % 3;
        c->ex[i] = c->x[j] - c->x[i];
        c->ey[i] = c->y[j] - c->y[i];
        c->tl[i] = (c->ey[i] < 0) || (c->ey[i] == 0 && c->ex[i] > 0);
    }
    minx = maxx = c->x[0];
    miny = maxy = c->y[0];
    for (i = 1; i < 3; i++) {
        if (c->x[i] < minx) minx = c->x[i];
        if (c->x[i] > maxx) maxx = c->x[i];
        if (c->y[i] < miny) miny = c->y[i];
        if (c->y[i] > maxy) maxy = c->y[i];
    }
    c->x0 = (int)ceil((double)(minx - 128) / 256.0);
    c->x1 = (int)floor((double)(maxx - 128) / 256.0);
    c->y0 = (int)ceil((double)(miny - 128) / 256.0);
    c->y1 = (int)floor((double)(maxy - 128) / 256.0);
    if (c->x0 < 0) c->x0 = 0;
    if (c->y0 < 0) c->y0 = 0;
    if (c->x1 > w - 1) c->x1 = w - 1;
    if (c->y1 > h - 1) c->y1 = h - 1;
    return c->x0 <= c->x1 && c->y0 <= c->y1;
}

/* Abgedeckte Pixel der Zeile py als ein Intervall [lo, hi] (das Dreieck ist
   konvex und e je Kante linear in px: e(px) = C - D*px mit D = 256*ey).
   Bedingung e >= thr (thr = 0 auf Top-Left-Kanten, sonst 1) ergibt je
   Kante eine Halbgerade, exakt per Ganzzahl-Division statt Pixeltest. */
static int cov_row_span(const CovTri *c, int py, int *lo_out, int *hi_out)
{
    long long sy = (long long)py * 256 + 128;
    long long lo = c->x0, hi = c->x1;
    int k;
    for (k = 0; k < 3; k++) {
        long long C = c->ex[k] * (sy - c->y[k]) - c->ey[k] * (128 - c->x[k]);
        long long D = 256 * c->ey[k];
        long long thr = c->tl[k] ? 0 : 1;
        if (D == 0) {
            if (C < thr) return 0;
        } else if (D > 0) {             /* px <= floor((C-thr)/D) */
            long long b = cov_fdiv(C - thr, D);
            if (b < hi) hi = b;
        } else {                        /* px >= ceil((thr-C)/-D) */
            long long b = -cov_fdiv(C - thr, -D);
            if (b > lo) lo = b;
        }
        if (lo > hi) return 0;
    }
    *lo_out = (int)lo;
    *hi_out = (int)hi;
    return 1;
}

/* Schicht eines neuen Dreiecks im aktuellen Batch (siehe "Schichten"):
 * 1 + hoechste Schicht der abgedeckten Pixel; die Pixel uebernehmen sie,
 * das Rechteck der Schicht waechst mit. Rueckgabe 0: das Dreieck deckt kein
 * Pixel ab. Je Zeile wird nur die abgedeckte Spanne besucht (cov_row_span). */
static int cov_layer(const HwVertex *t)
{
    const HwDrawState *st = &g_state;
    CovTri c;
    int px, py, m = 0;

    if (g_cov == NULL || g_lay == NULL || g_cov_w != g_target_w || g_cov_h != g_target_h) {
        free(g_cov);
        free(g_lay);
        g_cov_w = g_target_w;
        g_cov_h = g_target_h;
        g_cov = (uint16_t *)calloc((size_t)g_cov_w * (size_t)g_cov_h, sizeof(uint16_t));
        g_lay = (uint16_t *)calloc((size_t)g_cov_w * (size_t)g_cov_h, sizeof(uint16_t));
        g_cov_id = 1;
        if (g_cov == NULL || g_lay == NULL) {
            /* Ohne Abdeckungsfeld: jedes Dreieck eine eigene Schicht ueber
               das ganze Ziel (Reihenfolge wie Einzel-Draws). */
            free(g_cov);
            free(g_lay);
            g_cov = NULL;
            g_lay = NULL;
            g_cov_w = g_cov_h = 0;
            m = g_lay_n + 1;
            g_lay_x0[m] = 0; g_lay_y0[m] = 0;
            g_lay_x1[m] = g_target_w - 1; g_lay_y1[m] = g_target_h - 1;
            g_lay_n = m;
            return m;
        }
    }
    if (!cov_setup(&c, t, st->viewport_half_w, st->viewport_half_h,
                   st->viewport_corner_x, st->viewport_corner_y,
                   g_cov_w, g_cov_h))
        return 0;
    for (py = c.y0; py <= c.y1; py++) {
        const uint16_t *id = g_cov + (size_t)py * (size_t)g_cov_w;
        const uint16_t *ly = g_lay + (size_t)py * (size_t)g_cov_w;
        int lo, hi;
        if (!cov_row_span(&c, py, &lo, &hi)) continue;
        for (px = lo; px <= hi; px++)
            if (id[px] == g_cov_id && ly[px] > m) m = ly[px];
    }
    m++;
    for (py = c.y0; py <= c.y1; py++) {
        uint16_t *id = g_cov + (size_t)py * (size_t)g_cov_w;
        uint16_t *ly = g_lay + (size_t)py * (size_t)g_cov_w;
        int lo, hi;
        if (!cov_row_span(&c, py, &lo, &hi)) continue;
        for (px = lo; px <= hi; px++) {
            id[px] = g_cov_id;
            ly[px] = (uint16_t)m;
        }
    }
    if (m > g_lay_n) {
        g_lay_x0[m] = g_lay_y0[m] = 0x7FFFFFFF;
        g_lay_x1[m] = g_lay_y1[m] = -1;
        g_lay_n = m;
    }
    if (c.x0 < g_lay_x0[m]) g_lay_x0[m] = c.x0;
    if (c.y0 < g_lay_y0[m]) g_lay_y0[m] = c.y0;
    if (c.x1 > g_lay_x1[m]) g_lay_x1[m] = c.x1;
    if (c.y1 > g_lay_y1[m]) g_lay_y1[m] = c.y1;
    return m;
}

/* Rechteck der Schicht l fuer die interne Aufloesung um Dreieck t erweitern. */
static void lay_hr_grow(int l, const HwVertex *t)
{
    const HwDrawState *st = &g_state;
    float lo[2] = { 1e9f, 1e9f }, hi[2] = { -1e9f, -1e9f };
    int *q = g_lay_hr[l], b[4], i;
    for (i = 0; i < 3; i++) {
        float iw = 1.0f / t[i].pos[3];
        float x = (t[i].pos[0] * iw + 1.0f) * st->viewport_half_w + (float)st->viewport_corner_x;
        float y = (t[i].pos[1] * iw + 1.0f) * st->viewport_half_h + (float)st->viewport_corner_y;
        if (x < lo[0]) lo[0] = x;
        if (x > hi[0]) hi[0] = x;
        if (y < lo[1]) lo[1] = y;
        if (y > hi[1]) hi[1] = y;
    }
    /* Zwischenbilder liegen in der Huelle beider Lagen. */
    for (i = 0; g_mid_n && i < 3; i++) {
        float iw, x, y;
        if (memcmp(t[i].prev, t[i].pos, sizeof(t[i].prev)) == 0) continue;
        if (t[i].prev[3] == HW_MID_SKIP) break;
        if (!(t[i].prev[3] > 1e-4f)) {
            lo[0] = lo[1] = -1e9f;
            hi[0] = hi[1] = 1e9f;
            break;
        }
        iw = 1.0f / t[i].prev[3];
        x = (t[i].prev[0] * iw + 1.0f) * st->viewport_half_w + (float)st->viewport_corner_x;
        y = (t[i].prev[1] * iw + 1.0f) * st->viewport_half_h + (float)st->viewport_corner_y;
        if (x < lo[0]) lo[0] = x;
        if (x > hi[0]) hi[0] = x;
        if (y < lo[1]) lo[1] = y;
        if (y > hi[1]) hi[1] = y;
    }
    /* erst begrenzen, dann wandeln (sehr grosse Werte) */
    b[0] = lo[0] > 0.0f ? (int)fminf(lo[0], (float)g_target_w) : 0;
    b[1] = lo[1] > 0.0f ? (int)fminf(lo[1], (float)g_target_h) : 0;
    b[2] = hi[0] < (float)g_target_w ? (int)fmaxf(hi[0], -1.0f) : g_target_w - 1;
    b[3] = hi[1] < (float)g_target_h ? (int)fmaxf(hi[1], -1.0f) : g_target_h - 1;
    if (b[0] < q[0]) q[0] = b[0];
    if (b[1] < q[1]) q[1] = b[1];
    if (b[2] > q[2]) q[2] = b[2];
    if (b[3] > q[3]) q[3] = b[3];
}

/* Testzugang (tests/hw_selftest.c): Abdeckung eines Dreiecks als Maske. */
int hw_cov_tri_mask(const HwVertex t[3], float half_w, float half_h,
                    int corner_x, int corner_y, int w, int h,
                    unsigned char *mask)
{
    CovTri c;
    int py, px, n = 0;
    memset(mask, 0, (size_t)w * (size_t)h);
    if (!cov_setup(&c, t, half_w, half_h, corner_x, corner_y, w, h)) return 0;
    for (py = c.y0; py <= c.y1; py++) {
        int lo, hi;
        if (!cov_row_span(&c, py, &lo, &hi)) continue;
        for (px = lo; px <= hi; px++) { mask[(size_t)py * w + px] = 1; n++; }
    }
    return n;
}

unsigned hw_draw_serial(void) { return g_begin_serial; }

int hw_continue_draw(unsigned serial) {
    return g_ready && g_have_state && g_batch_ok && !g_guest_dirty &&
           serial == g_begin_serial &&
           g_state.tex_generation == gpu_pica_tex_generation();
}

static int hw_begin_draw_impl(const HwDrawState *st);
static int hw_begin_draw_l(const HwDrawState *st) {
    unsigned long long t0;
    int r;
    /* Fast-Path: derselbe Zustand wie der laufende Batch. */
    if (g_ready && g_have_state && g_batch_ok && !g_guest_dirty &&
        g_state.tex_generation == gpu_pica_tex_generation() &&
        memcmp(st, &g_state_in, sizeof(*st)) == 0)
        return 1;
    t0 = tex_diag_on() ? hw_now_us() : 0ull;
    pend_flush();
    g_batch_ok = 0;
    r = hw_begin_draw_impl(st);
    if (r) {
        g_state_in = *st;
        g_begin_serial++;
        g_batch_ok = 1;
        g_cov_track = pica_shader_blend(st) || pica_logic_active(st);
    }
    if (t0) g_dg_begin_us += hw_now_us() - t0;
    return r;
}

static int hw_begin_draw_impl(const HwDrawState *st) {
    D3D11_VIEWPORT vp;
    D3D11_RECT rc;
    D3D11_DEPTH_STENCIL_DESC ds;
    float w = 2.0f * st->viewport_half_w;
    float h = 2.0f * st->viewport_half_h;
    uint32_t dkey;
    int new_target = 0;

    if (!g_ready) return 0;
    if (!g_have_state || !same_target(&g_state, st) || g_guest_dirty) {
        /* Bei dirty hat der Software-Pfad (oder der Test) den Gastpuffer
           geaendert; dann darf der alte GPU-Stand nicht zurueckgeschrieben
           werden, sondern wird verworfen und neu aus dem Gast geladen. */
        if (g_have_state && !g_guest_dirty && g_rendered) hw_publish_l();
        {
            unsigned long long tl = tex_diag_on() ? hw_now_us() : 0ull;
            int ok = create_targets(st);
            if (tl) { g_dg_load_us += hw_now_us() - tl; g_dg_loads++; }
            if (!ok) {
                g_have_state = 0;
                g_rendered = 0;
                return 0;
            }
        }
        new_target = 1;
    }
    g_state = *st;
    /* Der Flush eines Zielwechsels (oben) schreibt das gerade gerenderte
       Ziel in den Gast und erhoeht dabei die Texturgeneration. Erst danach
       lesen: sonst sampelt der erste Draw nach dem Zielwechsel eine Textur,
       die genau dieses Ziel ist, mit dem alten Cache-Stand. */
    g_state.tex_generation = gpu_pica_tex_generation();
    g_have_state = 1;
    if (new_target && !g_tgt_reused) shadow_capture();

    bind_textures(&g_state);

    /* Schattenkopie fuer LogicOp/Shader-Blending: eine Momentaufnahme des
       Ziels vor diesem Draw (wie fb.GetPixel in sw_rasterizer.cpp). */
    {
        int shadow = pica_shader_blend(st) || pica_logic_active(st);
        g_shadow_on = shadow;
        if (shadow) {
            /* Die Kopie selbst entsteht in pend_flush direkt vor dem Draw. */
            ID3D11DeviceContext_PSSetShaderResources(g_ctx, 3, 1, &g_color_shadow_srv);
        } else {
            ID3D11DeviceContext_PSSetShaderResources(g_ctx, 3, 1, &g_tex_dummy);
        }
    }

    if (w <= 0.0f) w = 1.0f;
    if (h <= 0.0f) h = 1.0f;
    memset(&vp, 0, sizeof(vp));
    vp.TopLeftX = (float)st->viewport_corner_x;
    vp.TopLeftY = (float)st->viewport_corner_y;
    vp.Width = w;
    vp.Height = h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
    g_vp_nat = vp;

    if (st->scissor_mode == 3u) {
        rc.left = st->scissor_x1; rc.top = st->scissor_y1;
        rc.right = st->scissor_x2; rc.bottom = st->scissor_y2;
    } else {
        rc.left = 0; rc.top = 0; rc.right = g_target_w; rc.bottom = g_target_h;
    }
    ID3D11DeviceContext_RSSetScissorRects(g_ctx, 1, &rc);
    g_rc_nat = rc;

    dkey = (uint32_t)(st->depth_test | (st->depth_write << 1) |
                      (st->depth_func << 2));
    dkey = dkey * 33u + (uint32_t)(st->stencil_enable |
                                   (st->stencil_func << 1) |
                                   (st->stencil_input_mask << 4) |
                                   (st->stencil_write_mask << 12) |
                                   (st->stencil_fail_op << 20) |
                                   (st->stencil_zfail_op << 23) |
                                   (st->stencil_pass_op << 26));
    if (dkey != g_dss_key) {
        static const D3D11_COMPARISON_FUNC cmpf[8] = {
            D3D11_COMPARISON_NEVER, D3D11_COMPARISON_ALWAYS,
            D3D11_COMPARISON_EQUAL, D3D11_COMPARISON_NOT_EQUAL,
            D3D11_COMPARISON_LESS, D3D11_COMPARISON_LESS_EQUAL,
            D3D11_COMPARISON_GREATER, D3D11_COMPARISON_GREATER_EQUAL,
        };
        static const D3D11_STENCIL_OP stop[8] = {
            D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_ZERO,
            D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_INCR_SAT,
            D3D11_STENCIL_OP_DECR_SAT, D3D11_STENCIL_OP_INVERT,
            D3D11_STENCIL_OP_INCR, D3D11_STENCIL_OP_DECR,
        };
        memset(&ds, 0, sizeof(ds));
        ds.DepthEnable = (st->depth_test || st->depth_write) ? TRUE : FALSE;
        ds.DepthWriteMask = st->depth_write ? D3D11_DEPTH_WRITE_MASK_ALL
                                            : D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = st->depth_test ? cmpf[st->depth_func & 7u]
                                      : D3D11_COMPARISON_ALWAYS;
        ds.StencilEnable = st->stencil_enable ? TRUE : FALSE;
        ds.StencilReadMask = (UINT8)(st->stencil_input_mask & 0xFFu);
        ds.StencilWriteMask = (UINT8)(st->stencil_write_mask & 0xFFu);
        ds.FrontFace.StencilFunc = cmpf[st->stencil_func & 7u];
        ds.FrontFace.StencilFailOp = stop[st->stencil_fail_op & 7u];
        ds.FrontFace.StencilDepthFailOp = stop[st->stencil_zfail_op & 7u];
        ds.FrontFace.StencilPassOp = stop[st->stencil_pass_op & 7u];
        ds.BackFace = ds.FrontFace;
        if (g_dss) { ID3D11DepthStencilState_Release(g_dss); g_dss = NULL; }
        if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &ds, &g_dss))) {
            g_dss_key = 0xFFFFFFFFu;
            return 0;
        }
        g_dss_key = dkey;
    }

    /* Blend-/Schreibmaskenzustand 0x100..0x107/0x113. */
    {
        uint32_t bkey, mask;
        int shader_blend = pica_shader_blend(st);
        int ca_only = 0;
        float bf[4];
        bkey = (uint32_t)(st->blend_enable | (shader_blend << 1) |
                          ((st->logic_op & 0xFu) << 2) |
                          ((st->blend_eq_rgb & 7u) << 6) |
                          ((st->blend_eq_a & 7u) << 9) |
                          ((st->blend_src_rgb & 0xFu) << 12) |
                          ((st->blend_dst_rgb & 0xFu) << 16) |
                          ((st->blend_src_a & 0xFu) << 20) |
                          ((st->blend_dst_a & 0xFu) << 24) |
                          ((st->color_write_mask & 0xFu) << 28));
        bkey = bkey * 33u + (uint32_t)(st->color_write_enable | (st->blend_const << 1));
        if (bkey != g_bs_key) {
            static const D3D11_BLEND blendmap[16] = {
                D3D11_BLEND_ZERO, D3D11_BLEND_ONE,
                D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
                D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR,
                D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
                D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
                D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
                D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
                D3D11_BLEND_SRC_ALPHA_SAT, D3D11_BLEND_ONE,
            };
            static const D3D11_BLEND_OP eqmap[5] = {
                D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT,
                D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_OP_MIN,
                D3D11_BLEND_OP_MAX,
            };
            D3D11_BLEND_DESC bl;
            memset(&bl, 0, sizeof(bl));
            bl.AlphaToCoverageEnable = FALSE;
            bl.IndependentBlendEnable = FALSE;
            bl.RenderTarget[0].BlendEnable = (st->blend_enable && !shader_blend) ? TRUE : FALSE;
            bl.RenderTarget[0].SrcBlend = blendmap[st->blend_src_rgb & 0xFu];
            bl.RenderTarget[0].DestBlend = blendmap[st->blend_dst_rgb & 0xFu];
            bl.RenderTarget[0].BlendOp = eqmap[st->blend_eq_rgb < 5u ? st->blend_eq_rgb : 0u];
            bl.RenderTarget[0].SrcBlendAlpha = blendmap[st->blend_src_a & 0xFu];
            bl.RenderTarget[0].DestBlendAlpha = blendmap[st->blend_dst_a & 0xFu];
            bl.RenderTarget[0].BlendOpAlpha = eqmap[st->blend_eq_a < 5u ? st->blend_eq_a : 0u];
            mask = st->color_write_enable ? (st->color_write_mask & 0xFu) : 0u;
            bl.RenderTarget[0].RenderTargetWriteMask =
                (UINT8)(((mask & 1u) ? D3D11_COLOR_WRITE_ENABLE_RED : 0) |
                        ((mask & 2u) ? D3D11_COLOR_WRITE_ENABLE_GREEN : 0) |
                        ((mask & 4u) ? D3D11_COLOR_WRITE_ENABLE_BLUE : 0) |
                        ((mask & 8u) ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0));
            if (g_bs) { ID3D11BlendState_Release(g_bs); g_bs = NULL; }
            if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bl, &g_bs))) {
                g_bs_key = 0xFFFFFFFFu;
                return 0;
            }
            g_bs_key = bkey;
        }
        /* PICA-Konstanten: 10/11 = Farbe (r,g,b,a), 12/13 = Alpha. Nur
           wenn beide Familien vorkommen, uebernimmt der Shader. */
        {
            uint32_t f[4];
            int i, has_ca = 0, has_cc = 0;
            f[0] = st->blend_src_rgb; f[1] = st->blend_dst_rgb;
            f[2] = st->blend_src_a; f[3] = st->blend_dst_a;
            for (i = 0; i < 4; i++) {
                if ((f[i] & 0xFu) == 12u || (f[i] & 0xFu) == 13u) has_ca = 1;
                if ((f[i] & 0xFu) == 10u || (f[i] & 0xFu) == 11u) has_cc = 1;
            }
            ca_only = has_ca && !has_cc;
        }
        for (bkey = 0; bkey < 4u; bkey++) {
            uint32_t v = ca_only ? ((st->blend_const >> 24) & 0xFFu)
                                 : ((st->blend_const >> (8u * bkey)) & 0xFFu);
            bf[bkey] = (float)v / 255.0f;
        }
        memcpy(g_bs_bf, bf, sizeof(g_bs_bf));
        ID3D11DeviceContext_OMSetBlendState(g_ctx, g_bs, bf, 0xFFFFFFFFu);
    }

    {
        ID3D11RenderTargetView *rtv[1] = { g_color_rtv };
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, rtv, g_dsv);
    }
    ID3D11DeviceContext_OMSetDepthStencilState(g_ctx, g_dss,
                                               (UINT)(st->stencil_ref & 0xFFu));
    ID3D11DeviceContext_RSSetState(g_ctx, g_rs);
    ID3D11DeviceContext_IASetInputLayout(g_ctx, g_layout);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_ctx, g_ps, NULL, 0);
    set_constants(st, NULL);
    set_light_constants(st);
    return 1;
}

static int hw_triangles_impl(const HwVertex *v, int n);
static int hw_triangles_l(const HwVertex *v, int n) {
    unsigned long long t0 = tex_diag_on() ? hw_now_us() : 0ull;
    int r = hw_triangles_impl(v, n);
    if (t0) g_dg_tri_us += hw_now_us() - t0;
    return r;
}

void hw_triangle_mid(const HwVertex v[3])
{
    hw_lock_enter();
    if (g_ready && g_have_state && g_mid_n) {
        if (g_midx_n + 3 > HW_MIDX_CAP) pend_flush();
        memcpy(g_midx + g_midx_n, v, 3u * sizeof(*v));
        g_midx_n += 3;
        if (!g_batch_ok) pend_flush();
    }
    hw_lock_leave();
}

static int hw_triangles_impl(const HwVertex *v, int n) {
    int i;

    if (!g_ready || !g_have_state || v == NULL || n < 3) return 0;
    if (n % 3) n -= n % 3;
    for (i = 0; i < n; i++) {
        if (v[i].pos[3] == 0.0f) return 0;
    }
    /* Randdreiecke der Zwischenbilder kommen am Ende des Batches. Zaehlt die
       Reihenfolge, darf danach nichts mehr in denselben Batch: sonst lag eine
       Abdunklung, die ueber den Rand ragt, ueber dem Fenster davor. */
    if (g_midx_n > 0 && v[0].prev[3] != HW_MID_SKIP &&
        (!g_state.depth_test || !g_state.depth_write || pica_shader_blend(&g_state)))
        pend_flush();
    {
        /* Beruehrte Zeilen wie cov_setup (Viewport-Abbildung), mit einer
           Zeile Rand; nicht endliche Werte -> ganzes Ziel. */
        const HwDrawState *st = &g_state;
        float lo = 1e30f, hi = -1e30f;
        for (i = 0; i < n; i++) {
            float fy = (v[i].pos[1] / v[i].pos[3] + 1.0f) * st->viewport_half_h +
                       (float)st->viewport_corner_y;
            if (fy < lo) lo = fy;
            if (fy > hi) hi = fy;
        }
        if (lo == lo && hi == hi && lo > -1e7f && hi < 1e7f) {
            int y0 = (int)floorf(lo) - 1, y1 = (int)ceilf(hi) + 1;
            if (y0 < g_dirty_y0) g_dirty_y0 = y0;
            if (y1 > g_dirty_y1) g_dirty_y1 = y1;
        } else {
            g_dirty_y0 = 0;
            g_dirty_y1 = g_target_h - 1;
        }
    }
    if (g_cov_track) {
        /* Dreieck fuer Dreieck: Schicht bestimmen (siehe "Schichten") und
           anhaengen; pend_flush zeichnet je Schicht. Ein Dreieck ohne Pixel
           kommt in die oberste Schicht (nativ ohne Wirkung). */
        for (i = 0; i + 3 <= n; i += 3) {
            int l, before;
            if (g_pend_n + 3 > HW_PEND_CAP) pend_flush();
            g_dg_trk++;
            before = g_lay_n;
            l = cov_layer(v + i);
            if (l == 0) {
                /* oberste Schicht: in interner Aufloesung kann es doch
                   Pixel haben und gehoert ueber das bisher Gezeichnete */
                l = g_lay_n > 0 ? g_lay_n : 1;
                if (g_lay_n == 0) {
                    g_lay_x0[1] = g_lay_y0[1] = 0x7FFFFFFF;
                    g_lay_x1[1] = g_lay_y1[1] = -1;
                    g_lay_n = 1;
                }
            }
            if (g_scale > 1) {
                if (g_lay_n > before) {
                    g_lay_hr[g_lay_n][0] = g_lay_hr[g_lay_n][1] = 0x7FFFFFFF;
                    g_lay_hr[g_lay_n][2] = g_lay_hr[g_lay_n][3] = -1;
                }
                lay_hr_grow(l, v + i);
            }
            if (l > 1) g_dg_ovl++;
            g_tri_lay[g_pend_n / 3] = (uint16_t)l;
            memcpy(g_pend + g_pend_n, v + i, sizeof(HwVertex) * 3u);
            g_pend_n += 3;
        }
    } else {
        while (n > 0) {
            int k = n;
            if (k > HW_PEND_CAP) k = HW_PEND_CAP - HW_PEND_CAP % 3;
            if (g_pend_n + k > HW_PEND_CAP) pend_flush();
            memcpy(g_pend + g_pend_n, v, sizeof(HwVertex) * (size_t)k);
            g_pend_n += k;
            v += k;
            n -= k;
        }
    }
    if (!g_batch_ok) pend_flush();
    g_draws++;
    g_rendered = 1;
    if (g_state.depth_write ||
        (g_state.stencil_enable && g_state.stencil_write_mask != 0u &&
         (g_state.stencil_fail_op != 0u || g_state.stencil_zfail_op != 0u ||
          g_state.stencil_pass_op != 0u)))
        g_depth_dirty = 1;
    return 1;
}

/* ---- Veroeffentlichen und Ruecklesen bei Bedarf (Arbeitspaket 10) ------
 * Bisher las hw_flush_to_guest nach jeder Kommandoliste das Ziel synchron
 * zurueck: CopyResource in die Staging-Textur und Map(READ), das auf die GPU
 * wartet. Jeder Stillstand der GPU (Wechsel der Leistungsstufe) kam so direkt
 * im Spiel an. Jetzt veroeffentlicht hw_publish_l die Ergebnisse nur:
 *   - Kopie in die Staging-Textur des Ziels (GPU-Befehl, kein Warten),
 *   - je Teil (Farbe, Tiefe/Stencil) ein Eintrag HwPub,
 *   - Seitenschutz PAGE_NOACCESS auf den Gastbytes des Teils.
 * Zurueckgelesen (Map, Bytes in den Gast) wird erst, wenn jemand die Bytes
 * braucht - wie Azahars Rasterizer-Cache, der Seiten mit GPU-Inhalt als
 * RasterizerCachedMemory markiert und bei jedem CPU-Zugriff FlushRegion
 * ausfuehrt:
 *   - bekannte Leser/Schreiber melden sich vorher (hw_guest_access):
 *     Transfers, DMA, Dateizugriffe, Neuladen eines Ziels, Texturen,
 *     Software-Draws, Anzeige;
 *   - jeder andere Zugriff (Gastcode, Dienste) loest eine Zugriffsverletzung
 *     aus; pub_veh liest die betroffenen Eintraege zurueck und setzt die
 *     Ausfuehrung fort (Lesen und Schreiben: ein Schreibzugriff darf nicht
 *     spaeter vom Rueckschreiben ueberschrieben werden);
 *   - ein MemoryFill, der einen Teil vollstaendig ueberschreibt, verwirft ihn
 *     ohne Lesen (die Bytes waeren ohnehin weg).
 * Geschrieben wird ueber eine zweite Ansicht desselben Gastspeichers
 * (hw_set_guest_alias): die Seiten bleiben geschuetzt, bis alle Bytes stehen,
 * kein anderer Thread sieht einen halben Stand. Ohne Zweitansicht (z. B.
 * Selbsttests) wird beim Veroeffentlichen sofort zurueckgelesen (alter
 * Ablauf). Eine weitere Veroeffentlichung desselben Ziels vor dem Lesen
 * ersetzt den Inhalt der Staging-Textur (niemand hat den alten Stand
 * gesehen: jeder Zugriff haette ihn gelesen).
 * P3D (gpu.c): veroeffentlicht wird, bevor der Interrupt gemeldet wird; jeder
 * Zugriff danach sieht das fertige Ergebnis.
 * Bitgleich: es entstehen dieselben Gastbytes wie beim synchronen
 * Rueckschreiben, nur spaeter. */
/* Folgeschritt (2026-11-30, Branch readback2): die zwei verbliebenen
 * Wartestellen je Halbbild im 3D-Dialog werden ohne Ruecklesen bedient:
 *   - GPU-DisplayTransfer (hw_display_transfer_defer): liegt die Quelle eines
 *     DisplayTransfers ganz in einem ausstehenden RGBA8-Farbergebnis, kopiert
 *     die GPU dessen Inhalt in eine eigene Staging-Textur, und der Transfer
 *     wird selbst ein Eintrag (kind 1) ueber den Zielbytes. Beim Lesen
 *     entstehen die Quellbytes aus der Kopie (color_to_guest) und der Transfer
 *     laeuft mit demselben Kern wie bisher (gpu_pica_display_transfer_buf):
 *     bitgleich fuer alle Formate/Flags. Vorbild Azahars
 *     AccelerateDisplayTransfer/BlitSurfaces (Ziel bleibt auf der GPU), aber
 *     ohne eigene GPU-Formatumrechnung.
 *   - Textur ueber einem ausstehenden Ziel (tex_overlay): die betroffenen
 *     Kachelzeilen einer RGBA8/RGB8-Textur rechnet ein Pixelshader Byte fuer
 *     Byte aus der GPU-Kopie des Ziels (Umkehrung von color_to_guest) bzw. den
 *     uebrigen Gastbytes. Azahar liest in diesem Fall (Formate mit
 *     verschiedener Bytezahl, keine Umdeutung moeglich) zurueck.
 * Dafuer haelt jedes RGBA8-Farbergebnis (Breite/Hoehe Vielfache von 8) eine
 * GPU-Kopie (gp, aus einem Pool), die bei jeder Veroeffentlichung mitkopiert
 * wird (ver zaehlt die Staende). */
typedef struct {
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;  /* nur GPU-Kopien */
    int w, h, staging, used;
} HwPoolTex;
#define HW_POOL_N 40
static HwPoolTex g_pool[HW_POOL_N];

typedef struct {
    int used;
    int part;                       /* 0 Farbe, 1 Tiefe/Stencil */
    int kind;                       /* 0 Ziel, 1 verzoegerter DisplayTransfer */
    unsigned long long id, ver;
    HwDrawState st;                 /* Formate/Groessen des Ziels */
    int w, h;                       /* kind 1: Groesse der Quelle */
    unsigned char *mem;             /* Gastbytes des Teils (Hauptansicht) */
    uint32_t len;
    ID3D11Texture2D *stage;         /* AddRef (kind 1: aus dem Pool, sp) */
    HwPoolTex *gp, *sp;             /* GPU-Kopie (kind 0 Farbe; kind 1: der
                                       Quelle, fuer tex_overlay), Staging (kind 1) */
    uint32_t dt_in, dt_out, dt_flags, dt_soff;  /* kind 1: Register, Quelloffset */
    uintptr_t plo, phi;             /* geschuetzte Seiten (nur asynchron) */
    uint32_t dlo, dhi;              /* veraenderte Bytes [dlo, dhi) ab mem */
    /* Bytes [wlo, whi) ab mem gehoeren dem Eintrag (sonst 0..len). trim: ein
     * MemoryFill hat Anfang oder Ende ueberschrieben; Besitzer sind
     * abgemeldet (pub_post wie verworfen), gelesen wird nur das Fenster. */
    uint32_t wlo, whi;
    int trim;
    unsigned long long t_pub;
} HwPub;
static uint64_t g_rb_trim;          /* Diagnose: gestutzte Eintraege */
#define HW_PUB_N 16
static HwPub g_pub[HW_PUB_N];
static unsigned long long g_pub_next = 1;
static PVOID g_pub_veh;
static uintptr_t g_page = 4096;
/* Diagnose (HLE_RBTRACE): Veroeffentlichungen, Lesungen je Anlass, Warten. */
static int g_rbt = -1;
static unsigned long long g_rb_pub, g_rb_drop, g_rb_t0, g_rb_dt, g_rb_ov;
typedef struct { char why[64]; unsigned long long n, wait_us, delay_us; } HwRbStat;
static HwRbStat g_rbs[32];
typedef BOOL (WINAPI *HwSymInitFn)(HANDLE, PCSTR, BOOL);
typedef BOOL (WINAPI *HwSymFromAddrFn)(HANDLE, DWORD64, PDWORD64, void *);
static HwSymFromAddrFn g_sym_from;

static int rbt_on(void)
{
    if (g_rbt < 0) {
        const char *e = getenv("HLE_RBTRACE");
        g_rbt = (e && *e && *e != '0') ? 1 : 0;
    }
    return g_rbt;
}

static void rbt_stat(const char *why, unsigned long long wait_us, unsigned long long delay_us)
{
    int k;
    for (k = 0; k < 32; k++)
        if (g_rbs[k].n == 0 || strcmp(g_rbs[k].why, why) == 0) break;
    if (k == 32) return;
    if (g_rbs[k].n == 0) snprintf(g_rbs[k].why, sizeof(g_rbs[k].why), "%s", why);
    g_rbs[k].n++;
    g_rbs[k].wait_us += wait_us;
    g_rbs[k].delay_us += delay_us;
}

/* Alle 5 s: Veroeffentlichungen, verworfene und gelesene Eintraege (Anlass,
 * Zahl, Warten auf die GPU, mittlerer Abstand zur Veroeffentlichung). */
static void rbt_report(void)
{
    unsigned long long now = hw_now_us();
    int k;
    if (g_rb_t0 == 0ull) g_rb_t0 = now;
    if (now - g_rb_t0 < 5000000ull) return;
    g_rb_t0 = now;
    printf("[rbtrace] veroeffentlicht=%llu verworfen=%llu offen=%d gpu_transfer=%llu "
           "gpu_textur=%llu gestutzt=%llu\n", g_rb_pub, g_rb_drop, g_pub_used, g_rb_dt, g_rb_ov,
           (unsigned long long)g_rb_trim);
    for (k = 0; k < 32 && g_rbs[k].n; k++)
        printf("[rbtrace]   gelesen %s n=%llu warten_ms=%llu abstand_us=%llu\n", g_rbs[k].why,
               g_rbs[k].n, g_rbs[k].wait_us / 1000ull, g_rbs[k].delay_us / g_rbs[k].n);
    fflush(stdout);
    memset(g_rbs, 0, sizeof(g_rbs));
    g_rb_pub = g_rb_drop = g_rb_dt = g_rb_ov = 0;
    g_rb_trim = 0;
}

static int pub_live(unsigned long long id)
{
    int i;
    if (id == 0ull || g_pub_used == 0) return 0;
    for (i = 0; i < HW_PUB_N; i++)
        if (g_pub[i].used && g_pub[i].id == id) return 1;
    return 0;
}

static void pub_prot(uintptr_t lo, uintptr_t hi, DWORD prot)
{
    DWORD old;
    if (hi > lo) VirtualProtect((void *)lo, (SIZE_T)(hi - lo), prot, &old);
}

/* Pool fuer GPU-Kopien (RGBA8 mit SRV) und Staging-Texturen der verzoegerten
 * Transfers: dieselben Groessen kehren je Halbbild wieder. NULL = kein Platz
 * (der Aufrufer nimmt dann den bisherigen Weg). */
static HwPoolTex *pool_get(int w, int h, int staging)
{
    D3D11_TEXTURE2D_DESC td;
    HwPoolTex *p = NULL;
    int i;
    for (i = 0; i < HW_POOL_N; i++)
        if (g_pool[i].tex && !g_pool[i].used && g_pool[i].w == w && g_pool[i].h == h &&
            g_pool[i].staging == staging) { g_pool[i].used = 1; return &g_pool[i]; }
    for (i = 0; i < HW_POOL_N && p == NULL; i++)
        if (!g_pool[i].tex) p = &g_pool[i];
    for (i = 0; i < HW_POOL_N && p == NULL; i++)
        if (!g_pool[i].used) p = &g_pool[i];
    if (p == NULL) return NULL;
    if (p->srv) ID3D11ShaderResourceView_Release(p->srv);
    if (p->tex) ID3D11Texture2D_Release(p->tex);
    memset(p, 0, sizeof(*p));
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
    td.BindFlags = staging ? 0 : D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = staging ? D3D11_CPU_ACCESS_READ : 0;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &p->tex))) { p->tex = NULL; return NULL; }
    if (!staging && FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)p->tex,
                                                                 NULL, &p->srv))) {
        ID3D11Texture2D_Release(p->tex);
        memset(p, 0, sizeof(*p));
        return NULL;
    }
    p->w = w;
    p->h = h;
    p->staging = staging;
    p->used = 1;
    return p;
}

static void pool_release_all(void)
{
    int i;
    for (i = 0; i < HW_POOL_N; i++) {
        if (g_pool[i].srv) ID3D11ShaderResourceView_Release(g_pool[i].srv);
        if (g_pool[i].tex) ID3D11Texture2D_Release(g_pool[i].tex);
    }
    memset(g_pool, 0, sizeof(g_pool));
}

/* Quellbytes eines verzoegerten Transfers (pub_write, unter hw_lock). */
static unsigned char *g_dt_buf;
static size_t g_dt_cap;
/* Rechenpuffer fuer gestutzte Eintraege (pub_write). */
static unsigned char *g_trim_buf;
static uint32_t g_trim_cap;

/* MemoryFill (mode 1): verworfene Eintraege bleiben geschuetzt, bis der Fill
 * geschrieben ist (hw_guest_access_done); bis dahin zaehlen ihre Seiten wie
 * lebende Eintraege. Aufrufer haelt hw_lock ueber den ganzen Ablauf. */
#define HW_DEFER_N HW_PUB_N
static uintptr_t g_defer_lo[HW_DEFER_N], g_defer_hi[HW_DEFER_N];
static int g_defer_n, g_defer_on;

/* Seite pg (Startadresse) von einem lebenden Eintrag ausser e oder einem
 * aufgeschobenen Bereich geschuetzt? */
static int pub_page_covered(uintptr_t pg, const HwPub *e)
{
    int i;
    for (i = 0; i < HW_PUB_N; i++) {
        const HwPub *f = &g_pub[i];
        if (f->used && f != e && f->phi > f->plo && pg >= f->plo && pg < f->phi) return 1;
    }
    for (i = 0; i < g_defer_n; i++)
        if (pg >= g_defer_lo[i] && pg < g_defer_hi[i]) return 1;
    return 0;
}

/* Schutz von [lo, hi) aufheben, aber nur fuer Seiten, die kein anderer
 * lebender Eintrag (bzw. aufgeschobener Bereich) braucht: es gibt keinen
 * Moment, in dem eine fremde ausstehende Seite lesbar ist. */
static void pub_unprotect_range(uintptr_t lo, uintptr_t hi, const HwPub *e)
{
    uintptr_t pg = lo, run = 0;
    int in_run = 0;
    for (; pg < hi; pg += g_page) {
        int cov = pub_page_covered(pg, e);
        if (!cov && !in_run) { run = pg; in_run = 1; }
        if (cov && in_run) { pub_prot(run, pg, PAGE_READWRITE); in_run = 0; }
    }
    if (in_run) pub_prot(run, hi, PAGE_READWRITE);
}

static void pub_unprotect(HwPub *e)
{
    if (e->phi <= e->plo) return;
    pub_unprotect_range(e->plo, e->phi, e);
    e->plo = e->phi = 0;
}

/* Farbziel (RGBA8-Zeilen, D3D-Orientierung) ins PICA-Format nach st->color_mem:
 * 8x8-Morton-Kacheln, Zeilen von unten nach oben (wie p_fb_write). */
static void color_to_guest(const HwDrawState *st, uint32_t w, uint32_t h,
                           const unsigned char *cbase, uint32_t pitch)
{
    uint32_t cbpp = fmt_bpp(st->color_format);
    int x, y;
    if (st->color_mem == NULL) return;
    if (st->color_format == 0u && (w & 7u) == 0u && (h & 7u) == 0u &&
        (uint64_t)w * h * 4u <= st->color_size) {
        /* RGBA8 (Gast: A,B,G,R je Pixel) ohne Bereichspruefung je Pixel:
           das ganze Ziel liegt im Gastpuffer. Je 8er-Kachelzeile sind die
           Morton-Offsets xlut[x&7] fest; Ergebnis bitgleich zur
           allgemeinen Schleife unten (color_encode Format 0). */
        static const uint32_t xlut[8] = {0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15};
        static const uint32_t ylut[8] = {0x00, 0x02, 0x08, 0x0A, 0x20, 0x22, 0x28, 0x2A};
        for (y = 0; y < (int)h; y++) {
            uint32_t yp = h - 1u - (uint32_t)y;
            const uint32_t *row = (const uint32_t *)(cbase + (size_t)y * pitch);
            unsigned char *dst = st->color_mem +
                                 ((size_t)(yp & ~7u) * w + ylut[yp & 7u]) * 4u;
            uint32_t tx;
            for (tx = 0; tx < w; tx += 8u) {
                unsigned char *tile = dst + (size_t)tx * 8u * 4u;
                int k;
                for (k = 0; k < 8; k++) {
                    uint32_t v = row[tx + (uint32_t)k];   /* R,G,B,A (LE) */
                    v = (v >> 24) | ((v >> 8) & 0xFF00u) |
                        ((v << 8) & 0xFF0000u) | (v << 24);
                    memcpy(tile + xlut[k] * 4u, &v, 4);
                }
            }
        }
        return;
    }
    for (y = 0; y < (int)h; y++) {
        uint32_t yp = h - 1u - (uint32_t)y;
        const unsigned char *row = cbase + (size_t)y * pitch;
        for (x = 0; x < (int)w; x++) {
            uint32_t off = p_morton_offset((uint32_t)x, yp, cbpp) +
                           (yp & ~7u) * w * cbpp;
            unsigned char px[4];
            if ((size_t)off + cbpp > st->color_size) continue;
            px[0] = row[x * 4 + 0]; px[1] = row[x * 4 + 1];
            px[2] = row[x * 4 + 2]; px[3] = row[x * 4 + 3];
            color_encode(st->color_mem + off, st->color_format, px);
        }
    }
}

/* Staging-Inhalt von e in den Gast schreiben (Map wartet auf die GPU). */
static int pub_write(HwPub *e, unsigned long long *wait_us)
{
    D3D11_MAPPED_SUBRESOURCE m;
    HwDrawState st = e->st;
    unsigned char *dst = e->mem, *win = NULL;
    unsigned long long t0 = hw_now_us(), dt;
    if (g_gm_alias != NULL) dst = g_gm_alias + (e->mem - g_gm_base);
    /* Kein Teil schreibt hinter mem + len (len = min(w*h*bpp, Puffergroesse)). */
    if (e->part == 0) { if (st.color_size > e->len) st.color_size = e->len; }
    else if (st.depth_size > e->len) st.depth_size = e->len;
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)e->stage, 0,
                                       D3D11_MAP_READ, 0, &m)))
        return 0;
    dt = hw_now_us() - t0;
    g_dg_wait_us += dt;
    if (wait_us) *wait_us = dt;
    if (e->trim) {
        /* Gestutzter Eintrag (pub_access_l, MemoryFill ueber einen Teil):
           nur [wlo, whi) gehoert ihm noch. Ganz in einen Puffer mit den
           jetzigen Gastbytes rechnen, dann nur das Fenster uebernehmen. */
        if (g_trim_cap < e->len) {
            unsigned char *b = (unsigned char *)realloc(g_trim_buf, e->len);
            if (b != NULL) { g_trim_buf = b; g_trim_cap = e->len; }
        }
        if (g_trim_cap >= e->len) {
            win = dst;
            dst = g_trim_buf;
            memcpy(dst, win, e->len);
        }
    }
    if (e->kind == 1) {
        /* Verzoegerter DisplayTransfer: Quellbytes wie beim Ruecklesen der
           Quelle (RGBA8, ganze 8x8-Kacheln: jedes Byte geschrieben), dann
           der Transfer selbst mit dem Kern des CPU-Transfers. */
        size_t n = (size_t)e->w * (size_t)e->h * 4u;
        if (g_dt_buf != NULL && g_dt_cap >= n) {
            HwDrawState ts;
            memset(&ts, 0, sizeof(ts));
            ts.color_format = 0u;
            ts.color_mem = g_dt_buf;
            ts.color_size = (uint32_t)n;
            color_to_guest(&ts, (uint32_t)e->w, (uint32_t)e->h,
                           (const unsigned char *)m.pData, m.RowPitch);
            gpu_pica_display_transfer_buf(g_dt_buf + e->dt_soff, n - e->dt_soff, dst, e->len,
                                          e->dt_in, e->dt_out, e->dt_flags);
        }
    } else if (e->part == 0) {
        st.color_mem = dst;
        color_to_guest(&st, (uint32_t)e->w, (uint32_t)e->h, (const unsigned char *)m.pData,
                       m.RowPitch);
    } else {
        st.depth_mem = dst;
        depth_to_guest(&st, (const unsigned char *)m.pData, m.RowPitch, e->w, e->h);
    }
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)e->stage, 0);
    if (win != NULL && e->whi > e->wlo) memcpy(win + e->wlo, dst + e->wlo, e->whi - e->wlo);
    return 1;
}

/* Nach Lesen (resolved = 1) bzw. Verwerfen (0): Besitzer nachfuehren.
 * Aktuelles Ziel und Zielcache: Schattenkopie des Teils = jetzige Gastbytes
 * (wie shadow_capture nach dem frueheren Rueckschreiben); beim Verwerfen ist
 * der GPU-Inhalt veraltet -> Ziel neu laden. Oberflaechen: Hash bilden bzw.
 * ungueltig. */
/* Texturen, deren Zeilen aus der GPU-Kopie von Ergebnis id stammen, beim
 * naechsten Binden vollstaendig neu dekodieren. */
static void tex_forget_overlay(unsigned long long id)
{
    int i;
    for (i = 0; i < HW_TEX_CACHE_N; i++) {
        HwTexSlot *s = &g_texcache[i];
        if (!s->valid || (s->ov_id != id && s->ov_id2 != id)) continue;
        s->ov_id = s->ov_id2 = 0;
        s->force_full = 1;
        s->stale = 1;
    }
}

static void pub_post(HwPub *e, int resolved)
{
    int i, p = e->part;
    if (e->kind == 1) {
        /* Texturen mit Bytes aus dem Transfer (Fenster B): neu dekodieren. */
        tex_forget_overlay(e->id);
        /* Anzeigeflaeche des verzoegerten Transfers: ab jetzt per Hash der
           Gastbytes pruefen bzw. (verworfen) ungueltig. */
        for (i = 0; i < HW_DISP_N; i++) {
            HwDisp *d = &g_disp[i];
            if (d->pub != e->id) continue;
            d->pub = 0;
            if (resolved && d->valid) d->hash = fnv1a(gv(d->dst), d->len);
            else d->valid = 0;
        }
        return;
    }
    if (p == 0) {
        /* Texturen mit Kachelzeilen aus der GPU-Kopie (tex_overlay): Hash und
           src beschreiben noch die alten Gastbytes, die Textur das Ergebnis.
           Gelesen wie verworfen koennen spaeter wieder genau die alten Bytes
           im Gast stehen (z. B. MemoryFill auf den alten Wert), ohne dass
           Hash/Teil-Upload es merken -> beim naechsten Binden alles neu. */
        tex_forget_overlay(e->id);
    }
    if (g_pend_id[p] == e->id) {
        g_pend_id[p] = 0;
        if (!resolved) {
            g_sh_valid = 0;
        } else if (g_have_state && !g_sh_valid && !pub_live(g_pend_id[1 - p])) {
            shadow_capture();
        } else if (g_sh_valid) {
            if (p == 0 && g_sh_color_len != 0u && g_sh_color_len <= e->len)
                memcpy(g_sh_color, gv(e->mem), g_sh_color_len);
            if (p == 1 && g_sh_depth_len != 0u && g_sh_depth_len <= e->len)
                memcpy(g_sh_depth, gv(e->mem), g_sh_depth_len);
        }
    }
    for (i = 0; i < HW_TGT_N; i++) {
        HwTgt *t = &g_tgt[i];
        if (!t->used || t->pend[p] != e->id) continue;
        t->pend[p] = 0;
        if (!resolved) {
            t->sh_valid = 0;
            t->content_ok = 0;
        } else if (t->sh_valid) {
            if (p == 0 && t->sh_color_len != 0u && t->sh_color_len <= e->len)
                memcpy(t->sh_color, gv(e->mem), t->sh_color_len);
            if (p == 1 && t->sh_depth_len != 0u && t->sh_depth_len <= e->len)
                memcpy(t->sh_depth, gv(e->mem), t->sh_depth_len);
        }
    }
    for (i = 0; i < HW_SURF_N; i++) {
        HwSurf *sf = &g_surf[i];
        if (!sf->valid) continue;
        if (p == 0 && sf->cpend == e->id) {
            sf->cpend = 0;
            if (resolved && sf->clen != 0u && sf->clen <= e->len) sf->chash = fnv1a(gv(e->mem), sf->clen);
            else sf->cvalid = 0;
        }
        if (p == 1 && sf->dpend == e->id) {
            sf->dpend = 0;
            if (resolved && sf->dlen != 0u && sf->dlen <= e->len) sf->dhash = fnv1a(gv(e->mem), sf->dlen);
            else sf->dvalid = 0;
        }
    }
}

static void pub_free(HwPub *e)
{
    if (e->sp) e->sp->used = 0;
    else if (e->stage) ID3D11Texture2D_Release(e->stage);
    if (e->gp) e->gp->used = 0;
    memset(e, 0, sizeof(*e));
    g_pub_used--;
}

static void pub_resolve(HwPub *e, const char *why)
{
    unsigned long long wt = 0;
    unsigned long long delay = hw_now_us() - e->t_pub;
    pub_write(e, &wt);
    pub_unprotect(e);
    pub_post(e, 1);
    if (rbt_on()) rbt_stat(why, wt, delay);
    pub_free(e);
}

static void pub_drop(HwPub *e)
{
    if (g_defer_on && e->phi > e->plo && g_defer_n < HW_DEFER_N) {
        /* Seiten erst nach dem Fill freigeben (hw_guest_access_done). */
        g_defer_lo[g_defer_n] = e->plo;
        g_defer_hi[g_defer_n] = e->phi;
        g_defer_n++;
        e->plo = e->phi = 0;
    }
    pub_unprotect(e);
    pub_post(e, 0);
    g_rb_drop++;
    pub_free(e);
}

/* Seiten [a, b) nach Stutzen freigeben (waehrend eines MemoryFill erst nach
 * dem Fill, wie pub_drop). Seiten anderer Eintraege bleiben geschuetzt. */
static void pub_release_pages(uintptr_t a, uintptr_t b, const HwPub *e)
{
    if (b <= a) return;
    if (g_defer_on && g_defer_n < HW_DEFER_N) {
        g_defer_lo[g_defer_n] = a;
        g_defer_hi[g_defer_n] = b;
        g_defer_n++;
        return;
    }
    pub_unprotect_range(a, b, e);
}

/* MemoryFill [lo, hi) ueber Anfang oder Ende des Fensters von e (Spiel:
 * Bildschirmziel 240x400 oben, danach 240x320 unten an derselben Adresse
 * geloescht): statt zurueckzulesen gehoert dem Eintrag nur noch der Rest.
 * Die Besitzer werden wie beim Verwerfen abgemeldet (GPU-Inhalt != Gast),
 * beim Lesen schreibt pub_write nur das Fenster. 0 = nicht moeglich (Mitte
 * oder keine Zweitansicht). */
static int pub_trim(HwPub *e, uintptr_t lo, uintptr_t hi)
{
    uintptr_t base = (uintptr_t)e->mem, wl = base + e->wlo, wh = base + e->whi;
    uintptr_t plo, phi, olo = e->plo, ohi = e->phi;
    uint32_t nlo = e->wlo, nhi = e->whi;
    if (g_gm_alias == NULL || e->phi <= e->plo) return 0;
    if (lo <= wl && hi > wl && hi < wh) nlo = (uint32_t)(hi - base);
    else if (lo > wl && lo < wh && hi >= wh) nhi = (uint32_t)(lo - base);
    else return 0;
    if (!e->trim) {
        pub_post(e, 0);
        e->trim = 1;
    } else if (e->part == 0) {
        /* Jedes weitere Stutzen: Texturzeilen ausserhalb des neuen Fensters
           stammen noch aus der GPU-Kopie. */
        tex_forget_overlay(e->id);
    }
    e->ver++;                       /* neues Fenster = neuer Stand fuer tex_overlay */
    e->wlo = nlo;
    e->whi = nhi;
    if (e->dlo < nlo) e->dlo = nlo;
    if (e->dhi > nhi) e->dhi = nhi;
    if (e->dhi < e->dlo) e->dhi = e->dlo;          /* nichts mehr veraendert */
    plo = (base + nlo) & ~(g_page - 1);
    phi = (base + nhi + g_page - 1) & ~(g_page - 1);
    e->plo = plo;
    e->phi = phi;
    pub_release_pages(olo, plo, e);
    pub_release_pages(phi, ohi, e);
    g_rb_trim++;
    return 1;
}

/* Zugriff auf [p, p+len): mode 0 = lesen (nur Eintraege, deren veraenderte
 * Bytes [dlo, dhi) den Bereich ueberlappen, zurueckschreiben: ausserhalb
 * stehen im Gast schon dieselben Bytes), mode 2 = teilweise schreiben (jeder
 * ueberlappende Eintrag zuerst zurueck, sonst ueberschriebe ihn das spaetere
 * Rueckschreiben), mode 1 = vollstaendig ueberschreiben (ganz abgedeckte
 * Teile verwerfen, angeschnittene zurueckschreiben). Bytegenau: der
 * Aufrufer greift danach ueber die Zweitansicht zu (gv, hw_guest_access),
 * Seiten, die nur ein Nachbarziel teilt, bleiben geschuetzt und dessen
 * Ergebnis ausstehend. */
static void pub_access_l(const unsigned char *p, uint64_t len, int mode, const char *why)
{
    uintptr_t lo, hi;
    int i;
    if (g_pub_used == 0 || p == NULL || len == 0u) return;
    lo = (uintptr_t)p;
    hi = (uintptr_t)p + (uintptr_t)len;
    for (i = 0; i < HW_PUB_N; i++) {
        HwPub *e = &g_pub[i];
        uintptr_t elo, ehi;
        if (!e->used) continue;
        elo = (uintptr_t)e->mem + e->wlo;
        ehi = (uintptr_t)e->mem + e->whi;
        /* Lesen ausserhalb des Zeilenbands braucht kein Ruecklesen: dort sind
           GPU-Inhalt und Gastbytes gleich, und das spaetere Rueckschreiben
           schreibt dort dieselben Bytes. Ein Schreiber, der dort etwas
           aendert, ist entweder gemeldet (mode 1/2 -> vorher zurueck bzw.
           verworfen) oder loest am geschuetzten Seitenbereich den Handler aus
           (erst zurueck, dann schreiben). Schreibt die CPU vor dem
           Veroeffentlichen (waehrend der Liste) in das Ziel, ueberschreibt
           das Rueckschreiben dies wie das fruehere synchrone Rueckschreiben
           am Listenende - unabhaengig vom Zeilenband. */
        if (mode == 0) {
            if (e->dhi <= e->dlo) continue;     /* nichts veraendert */
            elo = (uintptr_t)e->mem + e->dlo;
            ehi = (uintptr_t)e->mem + e->dhi;
        }
        if (!(lo < ehi && elo < hi)) continue;
        if (mode == 1 && lo <= (uintptr_t)e->mem + e->wlo && (uintptr_t)e->mem + e->whi <= hi)
            pub_drop(e);
        else if (mode == 1 && pub_trim(e, lo, hi))
            continue;
        else
            pub_resolve(e, why);
    }
}

static void pub_resolve_all_l(const char *why)
{
    int i;
    for (i = 0; i < HW_PUB_N && g_pub_used; i++)
        if (g_pub[i].used) pub_resolve(&g_pub[i], why);
}

/* Diagnose: Funktionsname des Zugriffs (dbghelp erst bei HLE_RBTRACE). */
static void rbt_sym(DWORD64 rip, char *out, size_t n)
{
    struct { ULONG SizeOfStruct, TypeIndex; ULONG64 Reserved[2]; ULONG Index, Size;
             ULONG64 ModBase; ULONG Flags; ULONG64 Value, Address; ULONG Register, Scope,
             Tag, NameLen, MaxNameLen; char Name[128]; } si;
    DWORD64 d = 0;
    static int init;
    if (!init) {
        HMODULE h = LoadLibraryA("dbghelp.dll");
        init = 1;
        if (h) {
            HwSymInitFn fi = (HwSymInitFn)(void *)GetProcAddress(h, "SymInitialize");
            char dir[MAX_PATH], *sl;
            g_sym_from = (HwSymFromAddrFn)(void *)GetProcAddress(h, "SymFromAddr");
            GetModuleFileNameA(NULL, dir, MAX_PATH);
            sl = strrchr(dir, 0x5C);
            if (sl) *sl = 0;
            if (fi) fi(GetCurrentProcess(), dir, TRUE);
        }
    }
    memset(&si, 0, sizeof(si));
    si.SizeOfStruct = 88;
    si.MaxNameLen = 127;
    if (g_sym_from && g_sym_from(GetCurrentProcess(), rip, &d, &si))
        snprintf(out, n, "zugriff:%s", si.Name);
    else
        snprintf(out, n, "zugriff:?%llX", (unsigned long long)rip);
}

/* Zugriffsverletzung auf einer geschuetzten Seite: betroffene Eintraege
 * zurueckschreiben, Befehl wiederholen. Jeder Thread (Gast, GX-Worker,
 * Fenster); hw_lock ist rekursiv. */
static LONG CALLBACK pub_veh(EXCEPTION_POINTERS *ep)
{
    uintptr_t a;
    int i, hit = 0;
    char why[64];
    MEMORY_BASIC_INFORMATION mbi;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        ep->ExceptionRecord->NumberParameters < 2 || g_gm_base == NULL)
        return EXCEPTION_CONTINUE_SEARCH;
    a = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (a < (uintptr_t)g_gm_base || a >= (uintptr_t)g_gm_base + g_gm_size)
        return EXCEPTION_CONTINUE_SEARCH;
    snprintf(why, sizeof(why), "zugriff");
    hw_lock_enter();
    if (rbt_on()) rbt_sym((DWORD64)ep->ContextRecord->Rip, why, sizeof(why));
    for (i = 0; i < HW_PUB_N; i++) {
        HwPub *e = &g_pub[i];
        if (e->used && a >= e->plo && a < e->phi) {
            pub_resolve(e, why);
            hit = 1;
        }
    }
    /* Entscheidung unter der Sperre (niemand veroeffentlicht dazwischen neu):
       ist die Seite jetzt zugreifbar (ein anderer Thread hat den Eintrag
       inzwischen zurueckgeschrieben), Befehl wiederholen; eine neue
       Veroeffentlichung derselben Seite wuerde danach wieder hier landen.
       Sonst ist es kein Fehler unseres Seitenschutzes. */
    if (!hit && VirtualQuery((void *)a, &mbi, sizeof(mbi)) == sizeof(mbi) &&
        (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0)
        hit = 1;
    hw_lock_leave();
    return hit ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

/* Einen Teil des aktuellen Ziels veroeffentlichen; Rueckgabe Eintrags-Id. */
static unsigned long long pub_add(int part, ID3D11Texture2D *stage, ID3D11Texture2D *src)
{
    HwPub *e = NULL;
    int i;
    uint64_t len;
    unsigned char *mem = part ? g_state.depth_mem : g_state.color_mem;
    uint32_t cap = part ? g_state.depth_size : g_state.color_size;
    len = (uint64_t)g_target_w * (uint64_t)g_target_h *
          (part ? depth_bpp(g_state.depth_format) : fmt_bpp(g_state.color_format));
    if (len > cap) len = cap;
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)src);
    for (i = 0; i < HW_PUB_N; i++)
        if (g_pub[i].used && g_pub[i].kind == 0 && !g_pub[i].trim && g_pub[i].stage == stage &&
            g_pub[i].mem == mem && g_pub[i].part == part) { e = &g_pub[i]; break; }
    if (e == NULL) {
        uintptr_t nplo = (uintptr_t)mem & ~(g_page - 1);
        uintptr_t nphi = ((uintptr_t)mem + (uintptr_t)len + g_page - 1) & ~(g_page - 1);
        int defer0 = g_defer_n, held = 0;
        /* Neue Seiten zuerst schuetzen und fuer das Freigeben unten als belegt
           zaehlen (wie beim MemoryFill): keine Seite wird lesbar, waehrend
           ihr neuer Inhalt noch aussteht. */
        if (g_gm_alias != NULL && len != 0u && g_defer_n < HW_DEFER_N) {
            pub_prot(nplo, nphi, PAGE_NOACCESS);
            g_defer_lo[g_defer_n] = nplo;
            g_defer_hi[g_defer_n] = nphi;
            g_defer_n++;
            held = 1;
        }
        /* Aeltere Eintraege fuer dieselben Bytes (anderes D3D-Ziel, z. B.
           nach Verdraengen aus dem Zielcache): ganz ueberdeckte sind
           ueberholt (niemand hat sie gesehen) und fallen weg, angeschnittene
           zuerst zurueckschreiben - sonst entschiede die Tabellenreihenfolge,
           welcher Stand zuletzt im Gast landet. */
        for (i = 0; i < HW_PUB_N; i++) {
            HwPub *o = &g_pub[i];
            unsigned char *olo, *ohi;
            if (!o->used) continue;
            olo = o->mem + o->wlo;
            ohi = o->mem + o->whi;
            if (!(olo < mem + len && mem < ohi)) continue;
            if (mem <= olo && ohi <= mem + len) pub_drop(o);
            else pub_resolve(o, "ueberholt");
        }
        for (i = 0; i < HW_PUB_N; i++)
            if (!g_pub[i].used) { e = &g_pub[i]; break; }
        if (e == NULL) {
            HwPub *old = &g_pub[0];
            for (i = 1; i < HW_PUB_N; i++)
                if (g_pub[i].t_pub < old->t_pub) old = &g_pub[i];
            pub_resolve(old, "tabelle_voll");
            e = old;
        }
        if (held) g_defer_n = defer0;
        memset(e, 0, sizeof(*e));
        e->used = 1;
        e->part = part;
        e->id = g_pub_next++;
        e->stage = stage;
        ID3D11Texture2D_AddRef(stage);
        g_pub_used++;
        e->mem = mem;
        e->len = (uint32_t)len;
        e->wlo = 0;
        e->whi = (uint32_t)len;
        if (g_gm_alias != NULL && len != 0u) {
            e->plo = (uintptr_t)mem & ~(g_page - 1);
            e->phi = ((uintptr_t)mem + (uintptr_t)len + g_page - 1) & ~(g_page - 1);
            pub_prot(e->plo, e->phi, PAGE_NOACCESS);
        }
    }
    e->st = g_state;
    e->w = g_target_w;
    e->h = g_target_h;
    e->t_pub = hw_now_us();
    e->ver++;
    /* GPU-Kopie fuer GPU-DisplayTransfer und Texturen aus dem Ziel (siehe
       oben): nur RGBA8 in ganzen 8x8-Kacheln, dann schreibt color_to_guest
       jedes Byte des Teils und die Umkehrung ist eindeutig. */
    if (part == 0 && g_state.color_format == 0u && (g_target_w & 7) == 0 &&
        (g_target_h & 7) == 0 && len == (uint64_t)g_target_w * (uint64_t)g_target_h * 4u) {
        if (e->gp != NULL && (e->gp->w != g_target_w || e->gp->h != g_target_h)) {
            e->gp->used = 0;
            e->gp = NULL;
        }
        if (e->gp == NULL) e->gp = pool_get(g_target_w, g_target_h, 0);
        if (e->gp != NULL)
            ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)e->gp->tex,
                                             (ID3D11Resource *)src);
    } else if (e->gp != NULL) {
        e->gp->used = 0;
        e->gp = NULL;
    }
    {
        /* Veraenderte Zeilen -> Bytes: Zeile y liegt bei y' = h-1-y im
           8-Zeilen-Band (y'/8), Baender liegen hintereinander. */
        int y0 = g_dirty_y0 < 0 ? 0 : g_dirty_y0;
        int y1 = g_dirty_y1 > g_target_h - 1 ? g_target_h - 1 : g_dirty_y1;
        if (y0 <= y1) {
            uint64_t band = (uint64_t)g_target_w * 8u *
                            (part ? depth_bpp(g_state.depth_format) : fmt_bpp(g_state.color_format));
            uint64_t b0 = (uint64_t)(g_target_h - 1 - y1) / 8u;
            uint64_t b1 = (uint64_t)(g_target_h - 1 - y0) / 8u;
            uint64_t lo = b0 * band, hi = (b1 + 1u) * band;
            if (hi > e->len) hi = e->len;
            if (lo < hi) {
                if (e->dhi <= e->dlo) { e->dlo = (uint32_t)lo; e->dhi = (uint32_t)hi; }
                else {
                    if (lo < e->dlo) e->dlo = (uint32_t)lo;
                    if (hi > e->dhi) e->dhi = (uint32_t)hi;
                }
            }
        }
    }
    g_pend_id[part] = e->id;
    return e->id;
}

/* ---- GPU-DisplayTransfer (Folgeschritt, siehe "Veroeffentlichen") ------ */
/* Quelle [slo, shi) eines Transfers: genau ein lebender Eintrag ueberlappt
 * sie, er ist ein RGBA8-Farbergebnis mit GPU-Kopie, hat dort etwas veraendert
 * (sonst stimmen die Gastbytes schon: alter Weg), die ganze Quelle liegt in
 * seinem Fenster (gestutzte Eintraege: ausserhalb stehen andere Bytes als in
 * der GPU-Kopie) und das Ziel [dlo, dhi) ueberlappt ihn nicht. */
static HwPub *xfer_source(const unsigned char *slo, const unsigned char *shi,
                          const unsigned char *dlo, const unsigned char *dhi)
{
    HwPub *q = NULL;
    size_t need;
    int i, n = 0;
    for (i = 0; i < HW_PUB_N; i++) {
        HwPub *f = &g_pub[i];
        if (!f->used || !(f->mem + f->wlo < shi && slo < f->mem + f->whi)) continue;
        n++;
        q = f;
    }
    if (n != 1 || q->kind != 0 || q->part != 0 || q->gp == NULL || q->dhi <= q->dlo ||
        !(q->mem + q->dlo < shi && slo < q->mem + q->dhi))
        return NULL;
    if (slo < q->mem + q->wlo || shi > q->mem + q->whi) return NULL;
    if (dlo < q->mem + q->len && q->mem < dhi) return NULL;       /* Ziel != Quelle */
    need = (size_t)q->w * (size_t)q->h * 4u;
    if (g_dt_cap < need) {
        unsigned char *b = (unsigned char *)realloc(g_dt_buf, need);
        if (b == NULL) return NULL;
        g_dt_buf = b;
        g_dt_cap = need;
    }
    return q;
}

/* Verzoegerten DisplayTransfer (kind 1) aus der Quelle q ueber [dst, dst+no)
 * veroeffentlichen; r0..r2 = Register (dt_in/dt_out/dt_flags). gpu_copy:
 * zusaetzlich eine GPU-Kopie der Quelle, aus der tex_overlay die Zielbytes
 * rechnen kann (Arbeitspaket 13). */
static int xfer_publish(HwPub *q, const unsigned char *src, const unsigned char *dst,
                        uint64_t no, uint32_t r0, uint32_t r1, uint32_t r2, int gpu_copy)
{
    const int kind = 1;
    const unsigned char *dlo = dst, *dhi = dst + no;
    HwPub *e = NULL;
    HwPoolTex *sp;
    int i;
    /* Ziel: fruehere Ergebnisse dort. Ein gleicher verzoegerter Transfer
       (gleiches Ziel, gleiche Register) wird vollstaendig ueberschrieben und
       faellt weg (erst nach dem Schutz des neuen, siehe unten); alles andere
       zuerst in den Gast (wie "transfer_ziel"). */
    for (i = 0; i < HW_PUB_N; i++) {
        HwPub *f = &g_pub[i];
        if (!f->used || f == q || !(f->mem + f->wlo < dhi && dlo < f->mem + f->whi)) continue;
        if (f->kind == kind && !f->trim && f->mem == dst && f->len == no && f->dt_in == r0 &&
            f->dt_out == r1 && f->dt_flags == r2)
            continue;
        pub_resolve(f, "transfer_ziel");
    }
    for (i = 0; i < HW_PUB_N; i++)
        if (!g_pub[i].used) { e = &g_pub[i]; break; }
    if (e == NULL) return 0;
    sp = pool_get(q->w, q->h, 1);
    if (sp == NULL) return 0;
    pend_flush();
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)sp->tex,
                                     (ID3D11Resource *)q->gp->tex);
    memset(e, 0, sizeof(*e));
    e->used = 1;
    e->kind = kind;
    e->part = 0;
    e->id = g_pub_next++;
    e->ver = 1;
    e->w = q->w;
    e->h = q->h;
    e->mem = (unsigned char *)dst;
    e->len = (uint32_t)no;
    e->wlo = 0;
    e->whi = (uint32_t)no;
    e->stage = sp->tex;
    e->sp = sp;
    if (gpu_copy) {
        e->gp = pool_get(q->w, q->h, 0);
        if (e->gp != NULL)
            ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)e->gp->tex,
                                             (ID3D11Resource *)q->gp->tex);
    }
    e->dt_in = r0;
    e->dt_out = r1;
    e->dt_flags = r2;
    e->dt_soff = (uint32_t)(src - q->mem);
    e->dlo = 0;
    e->dhi = (uint32_t)no;
    e->t_pub = hw_now_us();
    g_pub_used++;
    e->plo = (uintptr_t)dst & ~(g_page - 1);
    e->phi = ((uintptr_t)dst + (uintptr_t)no + g_page - 1) & ~(g_page - 1);
    pub_prot(e->plo, e->phi, PAGE_NOACCESS);
    /* Jetzt den ueberholten gleichen Transfer verwerfen: seine Seiten sind
       vom neuen Eintrag gedeckt und bleiben geschuetzt (pub_page_covered). */
    for (i = 0; i < HW_PUB_N; i++) {
        HwPub *f = &g_pub[i];
        if (f->used && f != e && f->kind == kind && !f->trim && f->mem == dst && f->len == no)
            pub_drop(f);
    }
    ID3D11DeviceContext_Flush(g_ctx);
    if (rbt_on()) { g_rb_pub++; g_rb_dt++; rbt_report(); }
    return 1;
}

static int dt_defer_l(const unsigned char *src, uint64_t ni, const unsigned char *dst,
                      uint64_t no, uint32_t in_size, uint32_t out_size, uint32_t flags)
{
    const uint32_t in_w = in_size & 0xFFFFu, in_h = (in_size >> 16) & 0xFFFFu;
    const uint32_t out_w = out_size & 0xFFFFu, out_h = (out_size >> 16) & 0xFFFFu;
    const uint32_t ib = fb_fmt_bpp((flags >> 8) & 7u), ob = fb_fmt_bpp((flags >> 12) & 7u);
    const uint32_t scaling = (flags >> 24) & 3u;
    HwPub *q;

    if (!g_ready || g_gm_alias == NULL || g_pub_used == 0) return 0;
    /* Nur der gekachelte -> lineare Standardfall ohne Flip+Crop; dann liest
       der Kern nur [src, src + in_w*in_h*ib) und schreibt genau
       [dst, dst + (out_w>>hs)*(out_h>>vs)*ob) (ganze Kacheln, out <= in). */
    if ((flags & (8u | 2u | 0x20u)) != 0u || ((flags & 1u) && (flags & 4u)) || scaling > 2u ||
        ib == 0u || ob == 0u || in_w == 0u || in_h == 0u || out_w == 0u || out_h == 0u ||
        (in_w & 7u) != 0u || (in_h & 7u) != 0u || out_w > in_w || out_h > in_h)
        return 0;
    if (ni != (uint64_t)in_w * in_h * ib || no != (uint64_t)out_w * out_h * ob) return 0;
    q = xfer_source(src, src + ni, dst, dst + no);
    if (q == NULL) return 0;
    /* GPU-Kopie fuer Texturen ueber dem Ziel nur bei RGBA8-Eingang (OvPS
       dekodiert die Quellpixel als RGBA8). */
    return xfer_publish(q, src, dst, no, in_size, out_size, flags,
                        ((flags >> 8) & 7u) == 0u);
}

/* Id des lebenden verzoegerten Transfers mit Ziel dst (0 = keiner). */
static unsigned long long pub_transfer_at(const unsigned char *dst)
{
    int i;
    for (i = 0; i < HW_PUB_N && g_pub_used; i++)
        if (g_pub[i].used && g_pub[i].kind == 1 && !g_pub[i].trim && g_pub[i].mem == dst)
            return g_pub[i].id;
    return 0ull;
}

int hw_display_transfer_defer(const unsigned char *src, uint64_t ni, const unsigned char *dst,
                              uint64_t no, uint32_t in_size, uint32_t out_size, uint32_t flags)
{
    int r;
    if (!g_hw_cs_init) return 0;
    hw_lock_enter();
    r = dt_defer_l(src, ni, dst, no, in_size, out_size, flags);
    hw_lock_leave();
    return r;
}

/* ---- Texturen aus ausstehenden Zielen (Folgeschritt) -------------------- */
/* Kann OvPS die Bytes von f rechnen? Fenster A: RGBA8-Farbergebnis mit
 * GPU-Kopie; Fenster B (Arbeitspaket 13): verzoegerter DisplayTransfer mit
 * GPU-Kopie der Quelle. */
static int ov_kind_a(const HwPub *f) { return f->kind == 0 && f->part == 0 && f->gp != NULL; }
static int ov_kind_b(const HwPub *f) { return f->kind == 1 && f->gp != NULL; }

/* Welche ausstehenden Ergebnisse betrifft die Textur t? 0 = keins mit
 * veraenderten Bytes im Bereich (Gastbytes stimmen), 1 = hoechstens ein
 * Ziel (id/ver) und hoechstens ein verzoegerter Transfer (id2/ver2),
 * die tex_overlay bedienen kann (0 = keins), -1 = zuerst zuruecklesen.
 * Weitere Ergebnisse im Bereich werden vorher gelesen ("textur"). */
static int tex_pub_probe(const HwDrawState *st, const HwTexture *t, unsigned long long *id,
                         unsigned long long *ver, unsigned long long *id2,
                         unsigned long long *ver2)
{
    const unsigned char *lo = st->guest_mem + t->offset, *hi = lo + t->bytes;
    HwPub *qa = NULL, *qb = NULL;
    int i, n = 0;
    int fmt_ok = g_ov_ps != NULL && g_ov_cb != NULL && t->format <= 1u && t->width != 0u &&
                 t->height != 0u && (t->width & 7u) == 0u && (t->height & 7u) == 0u &&
                 t->width <= 4096u;
    for (i = 0; i < HW_PUB_N; i++) {
        HwPub *f = &g_pub[i];
        if (!f->used || f->dhi <= f->dlo) continue;
        if (!(f->mem + f->dlo < hi && lo < f->mem + f->dhi)) continue;
        n++;
        if (!fmt_ok) continue;
        if (qa == NULL && ov_kind_a(f)) qa = f;
        else if (qb == NULL && ov_kind_b(f)) qb = f;
    }
    if (n == 0) return 0;
    if (qa == NULL && qb == NULL) return -1;
    /* Die Fenster duerfen sich nicht ueberlappen (OvPS nimmt A zuerst). */
    if (qa != NULL && qb != NULL &&
        qa->mem + qa->wlo < qb->mem + qb->whi && qb->mem + qb->wlo < qa->mem + qa->whi)
        qb = NULL;
    /* Weitere Ergebnisse im Bereich, die die GPU hier nicht liefern kann:
       nur diese zuerst in den Gast. */
    for (i = 0; i < HW_PUB_N; i++) {
        HwPub *f = &g_pub[i];
        if (!f->used || f == qa || f == qb || f->dhi <= f->dlo) continue;
        if (f->mem + f->dlo < hi && lo < f->mem + f->dhi) pub_resolve(f, "textur");
    }
    *id = qa ? qa->id : 0ull;
    *ver = qa ? qa->ver : 0ull;
    *id2 = qb ? qb->id : 0ull;
    *ver2 = qb ? qb->ver : 0ull;
    return 1;
}

static ID3D11Buffer *g_ov_raw;
static ID3D11ShaderResourceView *g_ov_raw_srv;
static uint32_t g_ov_raw_cap;
static ID3D11Texture2D *g_ov_tmp;
static ID3D11RenderTargetView *g_ov_tmp_rtv;
static int g_ov_tmp_w, g_ov_tmp_h;

static void ov_release(void)
{
    if (g_ov_raw_srv) { ID3D11ShaderResourceView_Release(g_ov_raw_srv); g_ov_raw_srv = NULL; }
    if (g_ov_raw) { ID3D11Buffer_Release(g_ov_raw); g_ov_raw = NULL; }
    if (g_ov_tmp_rtv) { ID3D11RenderTargetView_Release(g_ov_tmp_rtv); g_ov_tmp_rtv = NULL; }
    if (g_ov_tmp) { ID3D11Texture2D_Release(g_ov_tmp); g_ov_tmp = NULL; }
    g_ov_raw_cap = 0;
    g_ov_tmp_w = g_ov_tmp_h = 0;
}

/* Kachelzeilen der Textur t, die die Ergebnisse id (Ziel, Fenster A) bzw. id2
 * (verzoegerter DisplayTransfer, Fenster B) ueberlappen, auf der GPU neu rechnen
 * (OvPS): je Texelbyte aus der GPU-Kopie des Ziels, aus dem Transfer (aus der
 * GPU-Kopie seiner Quelle gerechnet) bzw. aus den Gastbytes (uraw), dekodiert
 * wie hw_tex_decode_rows. Vorher hat texslot_upload das ganze Bild aus den
 * (alten) Gastbytes geladen. 0 = nicht moeglich (Aufrufer liest zurueck). */
static int tex_overlay(HwTexSlot *s, const HwDrawState *st, const HwTexture *t,
                       unsigned long long id, unsigned long long id2)
{
    HwPub *q = NULL, *q2 = NULL;
    const unsigned char *tex = st->guest_mem + t->offset, *a = NULL, *b = NULL;
    const unsigned char *tend;
    uint32_t bpp = t->format == 0u ? 4u : 3u;
    uint32_t th = t->height / 8u, strip = (t->width / 8u) * 64u * bpp, r0, r1, rows, nbytes;
    uint32_t u[8], v[16];
    D3D11_BOX box;
    D3D11_MAPPED_SUBRESOURCE map;
    int i;
    for (i = 0; i < HW_PUB_N; i++) {
        if (!g_pub[i].used) continue;
        if (id != 0ull && g_pub[i].id == id) q = &g_pub[i];
        if (id2 != 0ull && g_pub[i].id == id2) q2 = &g_pub[i];
    }
    if ((id != 0ull && (q == NULL || !ov_kind_a(q))) ||
        (id2 != 0ull && (q2 == NULL || !ov_kind_b(q2))) || (q == NULL && q2 == NULL) ||
        g_ov_ps == NULL || g_ov_cb == NULL || s->tex == NULL)
        return 0;
    tend = tex + (size_t)th * strip;
    /* Zeilenbereich: Vereinigung der Fenster im Bild */
    if (q != NULL) {
        const unsigned char *x0 = q->mem + q->wlo > tex ? q->mem + q->wlo : tex;
        const unsigned char *x1 = q->mem + q->whi < tend ? q->mem + q->whi : tend;
        if (x1 > x0) { a = x0; b = x1; }
    }
    if (q2 != NULL) {
        const unsigned char *x0 = q2->mem + q2->wlo > tex ? q2->mem + q2->wlo : tex;
        const unsigned char *x1 = q2->mem + q2->whi < tend ? q2->mem + q2->whi : tend;
        if (x1 > x0) {
            if (a == NULL || x0 < a) a = x0;
            if (b == NULL || x1 > b) b = x1;
        }
    }
    if (a == NULL || b <= a) return 1;            /* nichts im Bild */
    r0 = (uint32_t)((size_t)(a - tex) / strip);
    r1 = (uint32_t)(((size_t)(b - tex) + strip - 1u) / strip);
    if (r1 > th) r1 = th;
    rows = r1 - r0;
    nbytes = rows * strip;
    if (g_ov_raw_cap < ((nbytes + 3u) & ~3u)) {
        D3D11_BUFFER_DESC bd;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv;
        uint32_t cap = ((nbytes + 3u) & ~3u) + 65536u;
        if (g_ov_raw_srv) { ID3D11ShaderResourceView_Release(g_ov_raw_srv); g_ov_raw_srv = NULL; }
        if (g_ov_raw) { ID3D11Buffer_Release(g_ov_raw); g_ov_raw = NULL; }
        g_ov_raw_cap = 0;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = cap;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_ov_raw))) { g_ov_raw = NULL; return 0; }
        memset(&sv, 0, sizeof(sv));
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sv.BufferEx.FirstElement = 0;
        sv.BufferEx.NumElements = cap / 4u;
        sv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_ov_raw, &sv,
                                                         &g_ov_raw_srv))) {
            g_ov_raw_srv = NULL;
            return 0;
        }
        g_ov_raw_cap = cap;
    }
    if (g_ov_tmp_w < (int)t->width || g_ov_tmp_h < (int)(rows * 8u)) {
        int w = g_ov_tmp_w > (int)t->width ? g_ov_tmp_w : (int)t->width;
        int h = g_ov_tmp_h > (int)(rows * 8u) ? g_ov_tmp_h : (int)(rows * 8u);
        if (g_ov_tmp_rtv) { ID3D11RenderTargetView_Release(g_ov_tmp_rtv); g_ov_tmp_rtv = NULL; }
        if (g_ov_tmp) { ID3D11Texture2D_Release(g_ov_tmp); g_ov_tmp = NULL; }
        g_ov_tmp_w = g_ov_tmp_h = 0;
        if (!tex_rt_srv(w, h, &g_ov_tmp, &g_ov_tmp_rtv, NULL)) return 0;
        g_ov_tmp_w = w;
        g_ov_tmp_h = h;
    }
    /* Gastbytes der Zeilen (in den Ergebnisbereichen alt, dort liest der
       Shader aus den Kopien); Laenge auf ganze Woerter: Rest bleibt unbenutzt. */
    box.left = 0; box.right = nbytes & ~3u; box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
    if (box.right != 0u)
        ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_ov_raw, 0, &box,
                                              gv(tex + (size_t)r0 * strip), 0, 0);
    if ((nbytes & 3u) != 0u) {
        unsigned char tail[4] = {0, 0, 0, 0};
        memcpy(tail, gv(tex + (size_t)r0 * strip + (nbytes & ~3u)), nbytes & 3u);
        box.left = nbytes & ~3u; box.right = box.left + 4u;
        ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g_ov_raw, 0, &box,
                                              tail, 0, 0);
    }
    memset(u, 0, sizeof(u));
    memset(v, 0, sizeof(v));
    u[0] = t->width;
    u[1] = t->format;
    u[2] = bpp;
    if (q != NULL) {
        u[3] = (uint32_t)(int32_t)((tex + (size_t)r0 * strip) - q->mem);
        u[4] = q->whi;                   /* Fenster [wlo, whi) ab mem */
        u[5] = (uint32_t)q->w;
        u[6] = (uint32_t)q->h;
        u[7] = q->wlo;
    }
    if (q2 != NULL) {
        v[0] = (uint32_t)(int32_t)((tex + (size_t)r0 * strip) - q2->mem);
        v[1] = q2->whi;
        v[2] = q2->wlo;
        v[3] = (uint32_t)q2->kind;
        v[4] = (uint32_t)q2->w;
        v[5] = (uint32_t)q2->h;
        v[6] = q2->dt_soff;
        {
            uint32_t fl = q2->dt_flags, sc = (fl >> 24) & 3u;
            v[8] = (fl >> 12) & 7u;              /* Ausgangsformat */
            v[9] = fl & 1u;                      /* Flip */
            v[10] = sc;
            v[12] = (q2->dt_out & 0xFFFFu) >> (sc != 0u ? 1u : 0u);
            v[13] = ((q2->dt_out >> 16) & 0xFFFFu) >> (sc == 2u ? 1u : 0u);
            v[14] = q2->dt_in & 0xFFFFu;
        }
    }
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_ov_cb, 0,
                                       D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return 0;
    memcpy(map.pData, v, sizeof(v));
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_ov_cb, 0);
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &g_ov_tmp_rtv, NULL);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, q != NULL ? &q->gp->srv : &g_tex_dummy);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 3, 1, &g_ov_raw_srv);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 4, 1, q2 != NULL ? &q2->gp->srv : &g_tex_dummy);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 1, 1, &g_ov_cb);
    util_pass((int)t->width, (int)(rows * 8u), g_ov_ps, u);
    {
        ID3D11ShaderResourceView *null2[2] = { NULL, NULL };
        ID3D11Buffer *nullb = NULL;
        ID3D11DeviceContext_PSSetShaderResources(g_ctx, 3, 2, null2);
        ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 1, 1, &nullb);
    }
    util_unbind();
    box.left = 0; box.right = t->width; box.top = 0; box.bottom = rows * 8u;
    box.front = 0; box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(g_ctx, (ID3D11Resource *)s->tex, 0, 0, r0 * 8u, 0,
                                              (ID3D11Resource *)g_ov_tmp, 0, &box);
    if (rbt_on()) g_rb_ov++;
    return 1;
}

/* Ergebnisse des aktuellen Ziels gastsichtbar machen (siehe oben). Ohne
 * Zweitansicht sofort zurueckschreiben. Rueckgabe 1, wenn etwas anstand. */
static int hw_publish_l(void)
{
    unsigned long long cid = 0, did = 0;
    int i;
    if (!g_ready || !g_have_state) return 0;
    if (!g_rendered) return 0;
    if (!g_color_tex || !g_color_stage || g_target_w <= 0 || g_target_h <= 0)
        return 0;
    pend_flush();
    if (g_state.color_mem != NULL) cid = pub_add(0, g_color_stage, g_color_tex);
    /* Tiefe/Stencil nur, wenn in diesem Ziel seit der letzten
       Veroeffentlichung tatsaechlich Tiefe oder Stencil geschrieben wurde. Das
       vermeidet verlustbehaftete D24-Umwege ueber D32_FLOAT. */
    if (g_depth_dirty && g_state.depth_mem != NULL &&
        g_depth_dsv_tex != NULL && g_depth_stage != NULL) {
        did = pub_add(1, g_depth_stage, g_depth_dsv_tex);
        g_depth_writes++;
    }
    surf_after_publish(cid, did);
    g_dirty_y0 = 0x7FFFFFFF;
    g_dirty_y1 = -1;
    g_flushes++;
    g_rendered = 0;
    g_depth_dirty = 0;
    g_guest_dirty = 0;
    /* Render-to-Texture: der Gastpuffer ist (beim Lesen) neuer Texturinhalt. */
    gpu_pica_bump_tex_generation();
    if (rbt_on()) { g_rb_pub++; rbt_report(); }
    if (g_gm_alias == NULL) {
        for (i = 0; i < HW_PUB_N; i++)
            if (g_pub[i].used && (g_pub[i].id == cid || g_pub[i].id == did))
                pub_resolve(&g_pub[i], "sofort");
    } else {
        /* Kopien sofort an die GPU uebergeben. */
        ID3D11DeviceContext_Flush(g_ctx);
    }
    return 1;
}

/* Frueherer synchroner Ablauf (Selbsttests, gpu_pica_flush_guest):
 * veroeffentlichen und das aktuelle Ziel sofort zurueckschreiben. */
static int hw_flush_to_guest_l(void)
{
    int r = hw_publish_l(), i;
    for (i = 0; i < HW_PUB_N; i++)
        if (g_pub[i].used && (g_pub[i].id == g_pend_id[0] || g_pub[i].id == g_pend_id[1]))
            pub_resolve(&g_pub[i], "flush");
    return r;
}

static void pub_release_all(void)
{
    int i;
    for (i = 0; i < HW_PUB_N; i++) {
        if (!g_pub[i].used) continue;
        pub_unprotect(&g_pub[i]);
        pub_free(&g_pub[i]);
    }
    g_pend_id[0] = g_pend_id[1] = 0;
}

static void hw_list_begin_l(void) {
    /* Neue Kommandoliste: jede gebundene Textur wird hoechstens einmal per
       Byte-Hash gegen den Gastspeicher geprueft (CPU-Schreibzugriffe). */
    g_list_serial++;
    if (texpack_on() && g_scale > 1 && g_ready) {
        int n;
        pend_flush();                   /* texpack_step kann alte Bilder freigeben */
        for (n = 0; n < 3; n++) g_up_srv[n] = NULL;
        texpack_step(g_dev, g_ctx, vkd_active() ? vkd_vram() : 0ull);
    }
    if ((TF_REDRAW(g_texfilter) || TF_REDRAW(g_texfilter3)) && g_scale > 1 && g_ready &&
        (hwu_set_precompiled(vkd_active() ? vkd_vram() : 0ull),
         hwu_init(g_dev, g_ctx, (void *)g_pfn_d3d_compile))) {
        int n;
        pend_flush();                   /* hwu_step kann alte Bilder freigeben */
        for (n = 0; n < 3; n++) g_up_srv[n] = NULL;
        hwu_step(4 * 128 * 128);
    }
    g_batch_ok = 0;
    g_dg_lists++;
    /* Diagnose (HLE_HW_STATE/HLE_GTIME): Upload- und Dekodierrate. */
    if (tex_diag_on()) {
        static unsigned long long t0, up0, dec0, start;
        static unsigned long long d0, f0, l0, fl0, wt0, bg0, tr0, hs0, b0, ov0, tk0, lw0;
        unsigned long long now = hw_now_us();
        if (start == 0ull) start = now;
        if (t0 == 0ull) { t0 = now; up0 = 0ull; dec0 = 0ull; }
        if (now - t0 >= 5000000ull && now > t0) {
            double sec = (double)(now - t0) / 1000000.0;
            printf("[texcache] t=%.1fs uploads=%llu (%.1f/s) key=%llu hash=%llu teil=%llu "
                   "dekodier_ms=%llu (%.1f%%)\n", (double)(now - start) / 1000000.0,
                   g_tex_uploads - up0, (double)(g_tex_uploads - up0) / sec,
                   g_tex_upload_key, g_tex_upload_hash, g_tex_partial,
                   (g_tex_upload_us - dec0) / 1000ull,
                   100.0 * (double)(g_tex_upload_us - dec0) / 1000000.0 / sec);
            fflush(stdout);
            printf("[hwtime] listen=%llu draws=%llu batches=%llu flushes=%llu flush_ms=%llu "
                   "(warten %llu) begin_ms=%llu tri_ms=%llu hash_ms=%llu ovl=%llu/%llu "
                   "sperre_ms=%llu ziel_laden=%llu/%llums behalten=%llu geloescht=%llu\n",
                   g_dg_lists - l0, g_draws - d0, g_batches - b0, g_flushes - f0,
                   (g_dg_flush_us - fl0) / 1000ull, (g_dg_wait_us - wt0) / 1000ull,
                   (g_dg_begin_us - bg0) / 1000ull, (g_dg_tri_us - tr0) / 1000ull,
                   (g_dg_hash_us - hs0) / 1000ull, g_dg_ovl - ov0, g_dg_trk - tk0,
                   ((unsigned long long)g_lock_wait_us - lw0) / 1000ull,
                   g_dg_loads, g_dg_load_us / 1000ull, g_tgt_kept, g_tgt_clears);
            g_dg_loads = 0; g_dg_load_us = 0; g_tgt_kept = 0; g_tgt_clears = 0;
            lw0 = (unsigned long long)g_lock_wait_us;
            fflush(stdout);
            l0 = g_dg_lists; d0 = g_draws; f0 = g_flushes; fl0 = g_dg_flush_us;
            wt0 = g_dg_wait_us; bg0 = g_dg_begin_us; tr0 = g_dg_tri_us;
            hs0 = g_dg_hash_us; b0 = g_batches; ov0 = g_dg_ovl; tk0 = g_dg_trk;
            t0 = now; up0 = g_tex_uploads; dec0 = g_tex_upload_us;
        }
    }
    if (!g_ready || !g_have_state) return;
    /* Ausstehende Ergebnisse zuerst veroeffentlichen (falls ein Aufrufer den
     * Listenanfang ohne Listenende erreicht hat); danach ist der Gast (bzw.
     * das veroeffentlichte Ergebnis) der gueltige Stand. Ein noch nicht
     * zurueckgelesener Teil ist geschuetzt und damit unveraendert: kein
     * Vergleich (er wuerde die Bytes erst anfordern). */
    if (g_rendered && !g_guest_dirty) hw_publish_l();
    if (rbt_on()) rbt_report();
    if (g_sh_valid) {
        if (!pub_live(g_pend_id[0])) pub_access_l(g_state.color_mem, g_sh_color_len, 0, "liste");
        if (!pub_live(g_pend_id[1])) pub_access_l(g_state.depth_mem, g_sh_depth_len, 0, "liste");
    }
    if (!g_sh_valid ||
        (!pub_live(g_pend_id[0]) && g_sh_color_len != 0u && g_state.color_mem != NULL &&
         memcmp(gv(g_state.color_mem), g_sh_color, g_sh_color_len) != 0) ||
        (!pub_live(g_pend_id[1]) && g_sh_depth_len != 0u && g_state.depth_mem != NULL &&
         memcmp(gv(g_state.depth_mem), g_sh_depth, g_sh_depth_len) != 0)) {
        /* Die Gast-CPU hat das Ziel zwischen zwei Listen veraendert (oder es
         * gibt keine gueltige Schattenkopie): Ziel konservativ verwerfen,
         * der naechste Draw laedt es neu aus dem Gast. */
        g_have_state = 0;
        g_rendered = 0;
        g_guest_dirty = 0;
        shadow_invalidate();
        g_pend_id[0] = g_pend_id[1] = 0;
        g_sync_reloads++;
    } else {
        g_sync_kept++;
    }
}

/* ---- Oeffentliche Einstiege unter der Context-Sperre (M17) ------------- */
int hw_begin_draw(const HwDrawState *st)
{ int r; hw_lock_enter(); r = hw_begin_draw_l(st); hw_lock_leave(); return r; }
int hw_triangles(const HwVertex *v, int n)
{ int r; hw_lock_enter(); r = hw_triangles_l(v, n); hw_lock_leave(); return r; }
int hw_flush_to_guest(void)
{ int r; hw_lock_enter(); r = hw_flush_to_guest_l(); hw_lock_leave(); return r; }
void hw_list_begin(void) { hw_lock_enter(); hw_list_begin_l(); hw_lock_leave(); }
void hw_invalidate_guest(void) { hw_lock_enter(); hw_invalidate_guest_l(); hw_lock_leave(); }
void hw_invalidate_textures(void) { hw_lock_enter(); hw_invalidate_textures_l(); hw_lock_leave(); }
void hw_invalidate_texture_range(uint32_t offset, uint32_t bytes)
{ hw_lock_enter(); hw_invalidate_texture_range_l(offset, bytes); hw_lock_leave(); }
void hw_sync_guest(void) { hw_lock_enter(); hw_sync_guest_l(); hw_lock_leave(); }
int hw_publish(void) { int r; hw_lock_enter(); r = hw_publish_l(); hw_lock_leave(); return r; }
/* MemoryFill: wie hw_guest_access(p, len, 1, why), aber die Sperre bleibt
 * gehalten und verworfene Seiten bleiben geschuetzt, bis der Aufrufer den
 * Fill ueber den gelieferten Zeiger geschrieben hat und
 * hw_guest_access_done() ruft. Gastzugriffe in der Zwischenzeit warten im
 * Handler auf die Sperre und sehen danach die Fill-Bytes, nie den Stand vor
 * dem Rendern. */
unsigned char *hw_guest_fill_begin(const unsigned char *p, uint64_t len, const char *why)
{
    if (!g_hw_cs_init) return (unsigned char *)p;
    hw_lock_enter();
    g_defer_on = 1;
    pub_access_l(p, len, 1, why ? why : "fill");
    g_defer_on = 0;
    return gv(p);
}
void hw_guest_access_done(void)
{
    int i, n;
    if (!g_hw_cs_init) return;
    n = g_defer_n;
    g_defer_n = 0;          /* eigene Bereiche nicht mehr als belegt zaehlen */
    for (i = 0; i < n; i++) pub_unprotect_range(g_defer_lo[i], g_defer_hi[i], NULL);
    hw_lock_leave();
}
void hw_release_target(void) { hw_lock_enter(); hw_release_target_l(); hw_lock_leave(); }
unsigned char *hw_guest_access(const unsigned char *p, uint64_t len, int mode, const char *why)
{
    unsigned char *r;
    if (!g_hw_cs_init) return (unsigned char *)p;
    hw_lock_enter();
    pub_access_l(p, len, mode, why ? why : "extern");
    r = gv(p);
    hw_lock_leave();
    return r;
}
/* Zweitansicht des Gastspeichers (main.c): base und alias zeigen auf
 * dieselben Seiten. Erst damit wird asynchron veroeffentlicht. */
void hw_set_guest_alias(unsigned char *base, unsigned char *alias, size_t size)
{
    SYSTEM_INFO si;
    if (InterlockedCompareExchange(&g_hw_cs_init, 2, 0) == 0) {
        InitializeCriticalSection(&g_hw_cs);
        g_hw_cs_init = 1;
    }
    hw_lock_enter();
    GetSystemInfo(&si);
    if (si.dwPageSize != 0u) g_page = si.dwPageSize;
    /* Test auf anderen Rechnern: Seiten wie auf dem Mac (HLE_PAGE=16384) */
    if (getenv("HLE_PAGE") && atoi(getenv("HLE_PAGE")) == 16384) g_page = 16384;
    g_gm_base = base;
    g_gm_alias = alias;
    g_gm_size = size;
    if (alias != NULL && g_pub_veh == NULL)
        g_pub_veh = AddVectoredExceptionHandler(1, pub_veh);
    hw_lock_leave();
}

/* HLSL-Quelltext uebersetzen (d3dcompiler wird erst mit dem HW-Renderer
 * geladen); Rueckgabe ID3DBlob* oder NULL. Fuer runtime/gpu/hw_present.c. */
void *hw_compile_shader(const char *src, const char *entry, const char *profile)
{
    ID3DBlob *b = NULL, *err = NULL;
    if (!g_pfn_d3d_compile) return NULL;
    if (FAILED(g_pfn_d3d_compile(src, strlen(src), "hw", NULL, NULL, entry, profile, 0, 0,
                                 &b, &err))) {
        if (err) {
            fprintf(stderr, "[hw] %s: %s\n", entry, (char *)ID3D10Blob_GetBufferPointer(err));
            ID3D10Blob_Release(err);
        }
        return NULL;
    }
    return b;
}
