/* D3D11-Teilmenge auf Vulkan, siehe vk_d3d.h und docs/VULKAN.md.
 *
 * Regeln:
 *  - Alles, was Befehle aufzeichnet, laeuft unter hw_lock (ein Thread zur
 *    Zeit). Ausnahmen mit eigener Sperre: Shader anlegen, Speicher, Pipelines.
 *  - Deferred Contexts sind nur ein zweiter Satz Bindungen: ihre Befehle gehen
 *    sofort in denselben Befehlspuffer (sie werden unter hw_lock aufgezeichnet
 *    und gleich ausgefuehrt, dazwischen zeichnet niemand).
 *  - Jede Uebergabe an die GPU hat eine Nummer (Timeline-Semaphore); was eine
 *    Uebergabe benutzt, bleibt bis zu deren Ende liegen (last, Abfall).
 *  - Nur Funktionen, die auch MoltenVK (Mac) kennt: Vulkan 1.3 ohne
 *    Geometry-Shader, dazu push_descriptor. */
#define COBJMACROS
#include "vk_d3d.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include "../../third_party/vulkan/vulkan_core.h"
#ifdef _WIN32
#include "../../third_party/vulkan/vulkan_win32.h"
#define VK_DLL "vulkan-1.dll"
#define VK_SURF(X) X(CreateWin32SurfaceKHR)
#else
#include "vk_surface.h"
#define VK_DLL "libvulkan.so.1"
#define VK_SURF(X)
const char *vk_lib_path;
const char *const *(*vk_exts_fn)(uint32_t *n);
int (*vk_surface_fn)(void *instance, void *hwnd, uint64_t *surface);
#endif
#include "vk_spirv.h"

/* ---- Vulkan-Funktionen -------------------------------------------------- */
#define VK_GLOBAL(X) X(CreateInstance) X(EnumerateInstanceLayerProperties) X(EnumerateInstanceExtensionProperties) X(EnumerateInstanceVersion)
#define VK_INST(X) X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceFormatProperties) \
    X(EnumerateDeviceExtensionProperties) X(CreateDevice) X(GetDeviceProcAddr) \
    VK_SURF(X) X(DestroySurfaceKHR) X(GetPhysicalDeviceSurfaceSupportKHR) \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(GetPhysicalDeviceSurfaceFormatsKHR) \
    X(GetPhysicalDeviceSurfacePresentModesKHR)
#define VK_DEV(X) X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueWaitIdle) X(QueueSubmit2) \
    X(AllocateMemory) X(FreeMemory) X(MapMemory) X(CreateBuffer) X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(CreateImage) X(DestroyImage) \
    X(GetImageMemoryRequirements) X(BindImageMemory) X(CreateImageView) X(DestroyImageView) \
    X(CreateBufferView) X(DestroyBufferView) X(CreateSampler) X(DestroySampler) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateGraphicsPipelines) X(CreateComputePipelines) X(DestroyPipeline) X(CreatePipelineCache) \
    X(DestroyPipelineCache) X(GetPipelineCacheData) X(CreateCommandPool) X(DestroyCommandPool) \
    X(ResetCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CreateSemaphore) X(DestroySemaphore) X(GetSemaphoreCounterValue) X(WaitSemaphores) \
    X(CmdPipelineBarrier2) X(CmdBeginRendering) X(CmdEndRendering) X(CmdBindPipeline) \
    X(CmdPushDescriptorSetKHR) X(CmdBindVertexBuffers) X(CmdDraw) X(CmdDispatch) X(CmdSetViewport) \
    X(CmdSetScissor) X(CmdSetPrimitiveTopology) X(CmdSetDepthTestEnable) X(CmdSetDepthWriteEnable) \
    X(CmdSetDepthCompareOp) X(CmdSetStencilTestEnable) X(CmdSetStencilOp) X(CmdSetStencilCompareMask) \
    X(CmdSetStencilWriteMask) X(CmdSetStencilReference) X(CmdSetBlendConstants) X(CmdCopyBuffer) \
    X(CmdCopyImage) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdBlitImage) \
    X(CmdClearColorImage) X(CmdClearDepthStencilImage) X(CreateSwapchainKHR) X(DestroySwapchainKHR) \
    X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(QueuePresentKHR)
#define DECL(N) static PFN_vk##N vk##N;
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
VK_GLOBAL(DECL) VK_INST(DECL) VK_DEV(DECL)
#undef DECL

/* ---- Bindungsnummern wie tools/vk_shaders.py (SHIFT) --------------------- */
#define BIND_VS_B 0
#define BIND_VS_VB 30           /* Eckpunktpuffer fuer VSFilt */
#define BIND_PS_B 8
#define BIND_PS_T 16
#define BIND_PS_S 24
#define BIND_CS_T 16
#define BIND_CS_U 28
#define BIND_N 32

#define NCB 6
#define NSRV 8
#define NUAV 2
#define NSPEC 47

typedef struct Block Block;
typedef struct { Block *b; VkDeviceSize off, size; unsigned char *map; } Mem;
typedef struct Range { VkDeviceSize off, size; struct Range *next; } Range;
struct Block {
    VkDeviceMemory mem;
    VkDeviceSize size;
    uint32_t type;
    int img;
    unsigned char *map;
    Range *free;                /* nach off sortiert */
    Block *next;
};

enum { O_BUFFER, O_TEX, O_SRV, O_RTV, O_DSV, O_UAV, O_SHADER, O_LAYOUT, O_BLEND, O_DEPTH, O_RASTER,
       O_SAMPLER, O_LIST, O_CTX, O_DEV, O_BLOB };
typedef struct { const void *vtbl; volatile LONG ref; int kind; } Obj;

typedef struct Slice { VkBuffer buf; VkDeviceSize off; unsigned char *map; uint64_t last; struct Slice *next; } Slice;
typedef struct Page { VkBuffer buf; Mem mem; Slice *slices; struct Page *next; } Page;
typedef struct {
    Obj o;
    D3D11_BUFFER_DESC d;
    int dynamic;
    VkBuffer buf;               /* nicht dynamisch */
    Mem mem;
    VkPipelineStageFlags2 st;
    VkAccessFlags2 ac;
    int wr;
    Slice *cur, *head, *tail;   /* dynamisch: Warteschlange freier Scheiben */
    Page *pages;
    int nslices;
} Buf;

typedef struct {
    Obj o;
    D3D11_TEXTURE2D_DESC d;
    VkFormat fmt;
    VkImageAspectFlags aspect;
    VkImage img;
    Mem mem;
    VkImageLayout layout;
    VkPipelineStageFlags2 st;
    VkAccessFlags2 ac;
    int wr, extern_img;
    /* Staging: Puffer im Hauptspeicher; D24S8 liegt dort in zwei Ebenen */
    VkBuffer sbuf;
    uint64_t last;
    uint32_t pitch;
    unsigned char *shadow;      /* D24S8 zusammengesetzt */
    int map_mode;
} Tex;

typedef struct {                /* SRV, RTV, DSV, UAV */
    Obj o;
    Obj *res;
    VkImageView view;
    VkBufferView bview;
    int raw;
} View;

typedef struct {
    Obj o;
    int id;                     /* VKS_*, -1 = Geometry-Shader (Kennzeichen) */
    int nspec;
    uint32_t spec[NSPEC];
    uint32_t uid;
    VkPipeline cs;
} Shader;
typedef struct { Obj o; int n; } Layout;
typedef struct { Obj o; D3D11_RENDER_TARGET_BLEND_DESC rt; } Blend;
typedef struct { Obj o; D3D11_DEPTH_STENCIL_DESC d; } Depth;
typedef struct { Obj o; D3D11_RASTERIZER_DESC d; } Raster;
typedef struct { Obj o; VkSampler s; } Sampler;
typedef struct { Obj o; size_t n; unsigned char *p; } Blob;

typedef struct {
    Obj o;
    Shader *vs, *ps, *gs, *cs;
    Layout *il;
    Buf *vb;
    UINT vb_off, vb_stride;
    D3D11_PRIMITIVE_TOPOLOGY topo;
    Buf *vcb[NCB], *pcb[NCB], *gcb[1], *ccb[NCB];
    View *psrv[NSRV], *csrv[NSRV], *cuav[NUAV];
    Sampler *psmp[1];
    View *rtv, *dsv;
    Blend *bs;
    float bf[4];
    Depth *dss;
    UINT sref;
    Raster *rs;
    D3D11_VIEWPORT vp;
    D3D11_RECT rc;
} Ctx;

typedef struct { VkDescriptorType type[BIND_N]; unsigned char uint_tex[BIND_N]; uint32_t mask; } Refl;
typedef struct { VkShaderModule m; Refl r; } Module;

typedef struct { uint32_t mask, vs_mask; VkDescriptorType type[BIND_N]; VkDescriptorSetLayout set; VkPipelineLayout pl; } PLayout;

typedef struct {                /* Schluessel einer Grafik-Pipeline (ohne Luecken) */
    uint32_t vs, ps, nattr, cfmt, dfmt, clamp, strip;
    uint32_t blend[8];
} PKey;
typedef struct Pipe {
    PKey k;
    uint32_t hash;
    volatile LONG state;        /* 0 frei, 1 in Arbeit, 2 fertig, -1 fehlgeschlagen */
    VkPipeline p;
    PLayout *pl;
    Shader *ps;                 /* waehrend des Bauens gehalten */
    int ps_id;
    int sync;                   /* der Zeichen-Thread hat darauf gewartet */
} Pipe;
#define PIPE_N 8192

typedef struct { VkCommandPool pool; VkCommandBuffer cb; uint64_t serial; } Frame;
#define FRAME_N 24
typedef struct Chunk { VkBuffer buf; Mem mem; VkDeviceSize size; uint64_t last; struct Chunk *next; } Chunk;
#define CHUNK_SIZE (4u << 20)
typedef struct { int what; uint64_t serial; uint64_t h; Mem mem; } Trash;
enum { G_BUFFER, G_IMAGE, G_VIEW, G_BVIEW, G_PIPE, G_SEM, G_SAMPLER };

typedef struct {
    VkViewport vp;
    VkRect2D rc;
    uint32_t topo, dt, dw, dc, se, fail, zfail, pass, sfn, rmask, wmask, sref;
    float bf[4];
} Dyn;

struct VkdChain {
    HWND hwnd;
    VkSurfaceKHR surf;
    VkSwapchainKHR sc;
    int w, h, n;                /* w, h: angeforderte Groesse */
    VkFormat fmt;
    Tex *img[8];
    View *rtv[8];
    VkSemaphore done[8];
    VkSemaphore acq[9];         /* Ring: bis zum Ende der Uebergabe belegt */
    uint64_t acq_serial[9];
    int acq_i;
    uint32_t cur;
    int have;
    int dead;                   /* Flaeche verloren: Kette neu anlegen */
};

static struct {
    HMODULE dll;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue q;
    uint32_t qf;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mp;
    int d24s8;                  /* sonst D32S8 */
    int port;                   /* VK_KHR_portability_subset (Mac) */
    int alive, lost, valid, log;
    ID3D11Device *device;
    Ctx *imm;
    char cache[MAX_PATH];

    CRITICAL_SECTION mem_cs, obj_cs, pipe_cs, save_cs;
    Block *blocks;
    unsigned long long mem_total;

    VkSemaphore tl;
    uint64_t serial, done;      /* Nummer der laufenden Aufzeichnung; fertig */
    Frame frame[FRAME_N];
    int fi;
    VkCommandBuffer cb;         /* NULL = noch nicht begonnen */
    VkImageMemoryBarrier2 ib[24];
    VkBufferMemoryBarrier2 bb[24];
    int nib, nbb;
    int rendering;
    VkImageView r_col, r_dep;
    Tex *r_ctex, *r_dtex;
    VkPipeline b_pipe;
    Dyn dyn;
    int dyn_ok;
    Chunk *up, *up_free, *up_tail;  /* laufender Ladepuffer, Warteschlange */
    VkDeviceSize up_pos;
    Trash *trash;
    int ntrash, trash_cap;
    VkSemaphore wait_sem, sig_sem;

    Module mod[VKS_COUNT];
    PLayout pls[64];
    int npls;
    Pipe pipes[PIPE_N];
    int npipes;
    VkPipelineCache pc;
    int pc_new;
    volatile LONG uid;
    HANDLE ev, thr[3];
    volatile LONG stop;
    int queue[PIPE_N];
    unsigned qr, qw;
    PKey last_k;                /* zuletzt gefundene Pipeline */
    Pipe *last;

    Tex *black, *uzero;
    View *v_black, *v_uzero;
    Buf *zero;
    Sampler *smp;
    VkDebugUtilsMessengerEXT msg;
    VkBufferView zero_view;
} V;

int vkd_active(void) { return V.alive; }
const char *vkd_name(void) { return V.alive ? V.props.deviceName : ""; }

unsigned long long vkd_vram(void)
{
    unsigned long long n = 0;
    uint32_t i;
    for (i = 0; i < V.mp.memoryHeapCount; i++)
        if ((V.mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && V.mp.memoryHeaps[i].size > n)
            n = V.mp.memoryHeaps[i].size;
    return n;
}

static int ok(VkResult r, const char *what)
{
    if (r == VK_SUCCESS) return 1;
    if (r == VK_ERROR_DEVICE_LOST) {
        if (!V.lost) fprintf(stderr, "[vulkan] Grafikkarte antwortet nicht mehr (%s)\n", what);
        V.lost = 1;
    } else fprintf(stderr, "[vulkan] %s: Fehler %d\n", what, (int)r);
    return 0;
}

/* ---- Speicher ----------------------------------------------------------- */
static int mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < V.mp.memoryTypeCount; i++)
        if ((bits >> i & 1u) && (V.mp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

enum { M_GPU, M_WRITE, M_READ };
#define HV VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
#define HC VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
#define HA VK_MEMORY_PROPERTY_HOST_CACHED_BIT
#define DL VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT

static int mem_alloc_type(Mem *out, VkMemoryRequirements rq, uint32_t type, int img, int host)
{
    VkDeviceSize bs = 64ull << 20;
    Block *b;
    Range **pp, *r;
    if (rq.size > bs / 4) bs = rq.size;
    rq.size = (rq.size + 255) & ~(VkDeviceSize)255;
    if (bs < rq.size) bs = rq.size;
    if (rq.alignment < 256) rq.alignment = 256;
    if (bs == 64ull << 20)
        for (b = V.blocks; b; b = b->next) {
            if (b->type != type || b->img != img) continue;
            for (pp = &b->free; (r = *pp) != NULL; pp = &r->next) {
                VkDeviceSize a = (r->off + rq.alignment - 1) & ~(rq.alignment - 1);
                if (a + rq.size > r->off + r->size) continue;
                out->b = b; out->off = a; out->size = rq.size;
                out->map = b->map ? b->map + a : NULL;
                if (a > r->off) {               /* Verschnitt vorn bleibt frei */
                    VkDeviceSize end = r->off + r->size;
                    r->size = a - r->off;
                    if (end > a + rq.size) {
                        Range *n = (Range *)malloc(sizeof(*n));
                        if (!n) return 0;
                        n->off = a + rq.size; n->size = end - n->off;
                        n->next = r->next; r->next = n;
                    }
                } else {
                    r->off += rq.size; r->size -= rq.size;
                    if (r->size == 0) { *pp = r->next; free(r); }
                }
                return 1;
            }
        }
    {
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        b = (Block *)calloc(1, sizeof(*b));
        if (!b) return 0;
        ai.allocationSize = bs;
        ai.memoryTypeIndex = type;
        if (vkAllocateMemory(V.dev, &ai, NULL, &b->mem) != VK_SUCCESS) { free(b); return 0; }
        b->size = bs; b->type = type; b->img = img;
        if (host && vkMapMemory(V.dev, b->mem, 0, VK_WHOLE_SIZE, 0, (void **)&b->map) != VK_SUCCESS) {
            vkFreeMemory(V.dev, b->mem, NULL);
            free(b);
            return 0;
        }
        V.mem_total += bs;
        if (bs > rq.size) {
            b->free = (Range *)calloc(1, sizeof(Range));
            if (b->free) { b->free->off = rq.size; b->free->size = bs - rq.size; }
        }
        b->next = V.blocks; V.blocks = b;
        out->b = b; out->off = 0; out->size = rq.size; out->map = b->map;
    }
    return 1;
}

static int mem_alloc(Mem *out, VkMemoryRequirements rq, int use, int img)
{
    static const VkMemoryPropertyFlags want[3][3] = {
        { DL, 0, 0 }, { HV | HC | DL, HV | HC, HV | HC }, { HV | HC | HA, HV | HC, HV | HC } };
    int i, t, last = -1, r = 0;
    EnterCriticalSection(&V.mem_cs);
    for (i = 0; i < 3 && !r; i++) {
        t = mem_type(rq.memoryTypeBits, want[use][i]);
        if (t < 0 || t == last) continue;
        last = t;
        r = mem_alloc_type(out, rq, (uint32_t)t, img, use != M_GPU);
    }
    LeaveCriticalSection(&V.mem_cs);
    if (!r) fprintf(stderr, "[vulkan] kein Speicher (%llu KB)\n", (unsigned long long)rq.size >> 10);
    return r;
}

static void mem_free(Mem *m)
{
    Block *b = m->b, **bp;
    Range **pp, *r, *n;
    if (!b) return;
    EnterCriticalSection(&V.mem_cs);
    n = (Range *)malloc(sizeof(*n));
    if (n) {
        Range *prev = NULL;
        n->off = m->off; n->size = m->size;
        for (pp = &b->free; (r = *pp) != NULL && r->off < n->off; pp = &r->next) prev = r;
        n->next = r; *pp = n;
        if (r && n->off + n->size == r->off) { n->size += r->size; n->next = r->next; free(r); }
        if (prev && prev->off + prev->size == n->off) { prev->size += n->size; prev->next = n->next; free(n); }
    }
    if (b->free && b->free->off == 0 && b->free->size == b->size) {     /* ganz leer */
        for (bp = &V.blocks; *bp != b; bp = &(*bp)->next) { }
        *bp = b->next;
        V.mem_total -= b->size;
        vkFreeMemory(V.dev, b->mem, NULL);
        free(b->free);
        free(b);
    }
    LeaveCriticalSection(&V.mem_cs);
    m->b = NULL;
}

static int make_buffer(VkBuffer *buf, Mem *mem, VkDeviceSize size, VkBufferUsageFlags usage, int use)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements rq;
    ci.size = size;
    ci.usage = usage;
    if (!ok(vkCreateBuffer(V.dev, &ci, NULL, buf), "vkCreateBuffer")) { *buf = VK_NULL_HANDLE; return 0; }
    vkGetBufferMemoryRequirements(V.dev, *buf, &rq);
    if (!mem_alloc(mem, rq, use, 0)) { vkDestroyBuffer(V.dev, *buf, NULL); *buf = VK_NULL_HANDLE; return 0; }
    return ok(vkBindBufferMemory(V.dev, *buf, mem->b->mem, mem->off), "vkBindBufferMemory");
}

/* ---- Abfall: freigeben, wenn die GPU fertig ist -------------------------- */
static void trash_do(Trash *t)
{
    switch (t->what) {
    case G_BUFFER: vkDestroyBuffer(V.dev, (VkBuffer)t->h, NULL); break;
    case G_IMAGE: vkDestroyImage(V.dev, (VkImage)t->h, NULL); break;
    case G_VIEW: vkDestroyImageView(V.dev, (VkImageView)t->h, NULL); break;
    case G_BVIEW: vkDestroyBufferView(V.dev, (VkBufferView)t->h, NULL); break;
    case G_PIPE: vkDestroyPipeline(V.dev, (VkPipeline)t->h, NULL); break;
    case G_SEM: vkDestroySemaphore(V.dev, (VkSemaphore)t->h, NULL); break;
    case G_SAMPLER: vkDestroySampler(V.dev, (VkSampler)t->h, NULL); break;
    }
    mem_free(&t->mem);
}

static void trash_add(int what, uint64_t h, Mem *mem)
{
    Trash t;
    memset(&t, 0, sizeof(t));
    t.what = what; t.h = h; t.serial = V.serial;
    if (mem) { t.mem = *mem; mem->b = NULL; }
    if (!h && !t.mem.b) return;
    EnterCriticalSection(&V.obj_cs);
    if (V.ntrash == V.trash_cap) {
        int n = V.trash_cap ? V.trash_cap * 2 : 256;
        Trash *p = (Trash *)realloc(V.trash, sizeof(Trash) * (size_t)n);
        if (p) { V.trash = p; V.trash_cap = n; }
    }
    if (V.ntrash < V.trash_cap) V.trash[V.ntrash++] = t;
    LeaveCriticalSection(&V.obj_cs);
}

static void trash_collect(void)
{
    int i, n = 0;
    EnterCriticalSection(&V.obj_cs);
    for (i = 0; i < V.ntrash; i++) {
        if (V.trash[i].serial <= V.done) trash_do(&V.trash[i]);
        else V.trash[n++] = V.trash[i];
    }
    V.ntrash = n;
    LeaveCriticalSection(&V.obj_cs);
}

/* ---- Befehlspuffer ------------------------------------------------------ */
static void poll_done(void)
{
    uint64_t v = 0;
    if (vkGetSemaphoreCounterValue(V.dev, V.tl, &v) == VK_SUCCESS && v > V.done) V.done = v;
}

static int wait_serial(uint64_t s)
{
    VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    if (V.lost) return 0;
    if (s <= V.done) return 1;
    /* Meist fehlen nur Mikrosekunden: erst nachsehen, dann schlafen legen */
    {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        do {
            int i;
            poll_done();
            if (s <= V.done) return 1;
            for (i = 0; i < 64; i++) YieldProcessor();
            QueryPerformanceCounter(&b);
        } while ((b.QuadPart - a.QuadPart) * 1000 < f.QuadPart);
    }
    wi.semaphoreCount = 1;
    wi.pSemaphores = &V.tl;
    wi.pValues = &s;
    if (!ok(vkWaitSemaphores(V.dev, &wi, 10000000000ull), "Warten auf die Grafikkarte")) return 0;
    poll_done();
    return 1;
}

static VkCommandBuffer cmd(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    Frame *f;
    if (V.cb) return V.cb;
    V.fi = (V.fi + 1) % FRAME_N;
    f = &V.frame[V.fi];
    wait_serial(f->serial);
    vkResetCommandPool(V.dev, f->pool, 0);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f->cb, &bi);
    f->serial = V.serial;
    V.cb = f->cb;
    V.b_pipe = VK_NULL_HANDLE;
    V.dyn_ok = 0;
    return V.cb;
}

static void end_render(void)
{
    if (V.rendering) vkCmdEndRendering(V.cb);
    V.rendering = 0;
}

static void barriers(void)
{
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    if (V.nib == 0 && V.nbb == 0) return;
    cmd();
    end_render();
    di.imageMemoryBarrierCount = (uint32_t)V.nib;
    di.pImageMemoryBarriers = V.ib;
    di.bufferMemoryBarrierCount = (uint32_t)V.nbb;
    di.pBufferMemoryBarriers = V.bb;
    vkCmdPipelineBarrier2(V.cb, &di);
    V.nib = V.nbb = 0;
}

static void submit(void)
{
    VkSubmitInfo2 si = { VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
    VkCommandBufferSubmitInfo ci = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
    VkSemaphoreSubmitInfo w = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO }, s[2] = { { 0 } };
    if (V.nib || V.nbb) barriers();
    if (!V.cb) return;
    end_render();
    vkEndCommandBuffer(V.cb);
    ci.commandBuffer = V.cb;
    s[0].sType = s[1].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    s[0].semaphore = V.tl;
    s[0].value = V.serial;
    s[0].stageMask = s[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    s[1].semaphore = V.sig_sem;
    w.semaphore = V.wait_sem;
    w.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &ci;
    si.signalSemaphoreInfoCount = V.sig_sem ? 2u : 1u;
    si.pSignalSemaphoreInfos = s;
    si.waitSemaphoreInfoCount = V.wait_sem ? 1u : 0u;
    si.pWaitSemaphoreInfos = &w;
    ok(vkQueueSubmit2(V.q, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit2");
    V.cb = VK_NULL_HANDLE;
    V.wait_sem = V.sig_sem = VK_NULL_HANDLE;
    V.serial++;
    poll_done();
    trash_collect();
}

static void use_tex(Tex *t, VkImageLayout l, VkPipelineStageFlags2 st, VkAccessFlags2 ac, int wr)
{
    VkImageMemoryBarrier2 *b;
    if (t->layout == l && !wr && !t->wr && (t->st & st) == st && (t->ac & ac) == ac) return;
    if (V.nib == 24) barriers();
    b = &V.ib[V.nib++];
    memset(b, 0, sizeof(*b));
    b->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b->srcStageMask = t->st;
    b->srcAccessMask = t->wr ? t->ac : 0;
    b->dstStageMask = st;
    b->dstAccessMask = ac;
    b->oldLayout = t->layout;
    b->newLayout = l;
    b->srcQueueFamilyIndex = b->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b->image = t->img;
    b->subresourceRange.aspectMask = t->aspect;
    b->subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b->subresourceRange.layerCount = 1;
    if (t->layout == l && !wr && !t->wr) { t->st |= st; t->ac |= ac; }
    else { t->st = st; t->ac = ac; }
    t->layout = l;
    t->wr = wr;
}

static void use_buf(Buf *b, VkPipelineStageFlags2 st, VkAccessFlags2 ac, int wr)
{
    VkBufferMemoryBarrier2 *m;
    if (b->dynamic) return;
    if (!wr && !b->wr && (b->st & st) == st && (b->ac & ac) == ac) return;
    if (V.nbb == 24) barriers();
    m = &V.bb[V.nbb++];
    memset(m, 0, sizeof(*m));
    m->sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    m->srcStageMask = b->st;
    m->srcAccessMask = b->wr ? b->ac : 0;
    m->dstStageMask = st;
    m->dstAccessMask = ac;
    m->srcQueueFamilyIndex = m->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    m->buffer = b->buf;
    m->size = VK_WHOLE_SIZE;
    if (!wr && !b->wr) { b->st |= st; b->ac |= ac; }
    else { b->st = st; b->ac = ac; }
    b->wr = wr;
}

/* n Bytes Ladepuffer fuer die laufende Uebergabe. */
static unsigned char *upload(VkDeviceSize n, VkBuffer *buf, VkDeviceSize *off)
{
    Chunk *c;
    n = (n + 255) & ~(VkDeviceSize)255;
    cmd();
    if (!V.up || V.up_pos + n > V.up->size) {
        if (V.up) {
            if (V.up->size > CHUNK_SIZE) {
                trash_add(G_BUFFER, (uint64_t)V.up->buf, &V.up->mem);
                free(V.up);
            } else {                            /* hinten anstellen */
                V.up->next = NULL;
                if (V.up_tail) V.up_tail->next = V.up; else V.up_free = V.up;
                V.up_tail = V.up;
            }
            V.up = NULL;
        }
        poll_done();
        c = V.up_free;
        if (n <= CHUNK_SIZE && c && c->last <= V.done) {
            V.up_free = c->next;
            if (!V.up_free) V.up_tail = NULL;
        } else {
            c = (Chunk *)calloc(1, sizeof(*c));
            if (!c) return NULL;
            c->size = n > CHUNK_SIZE ? n : CHUNK_SIZE;
            if (!make_buffer(&c->buf, &c->mem, c->size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, M_WRITE)) {
                free(c);
                return NULL;
            }
        }
        V.up = c;
        V.up_pos = 0;
    }
    c = V.up;
    c->last = V.serial;
    *buf = c->buf;
    *off = V.up_pos;
    V.up_pos += n;
    return c->mem.map + *off;
}

/* ---- Shader: Bindungen aus dem SPIR-V lesen ------------------------------ */
static void reflect(const uint32_t *w, size_t n, Refl *r)
{
    uint32_t bound = w[3], *op, *a, *b, *bind, *sampled;
    size_t i;
    memset(r, 0, sizeof(*r));
    op = (uint32_t *)calloc((size_t)bound * 5u, sizeof(uint32_t));
    if (!op) return;
    a = op + bound; b = a + bound; bind = b + bound; sampled = bind + bound;
    for (i = 5; i < n; i += w[i] >> 16) {
        uint32_t o = w[i] & 0xFFFFu;
        if ((w[i] >> 16) == 0) break;
        if (o == 71 && w[i + 2] == 33) bind[w[i + 1]] = w[i + 3] + 1u;          /* OpDecorate Binding */
        else if (o == 21) { op[w[i + 1]] = 21; }                                  /* OpTypeInt */
        else if (o == 25) {                                                       /* OpTypeImage */
            op[w[i + 1]] = 25; a[w[i + 1]] = w[i + 3]; b[w[i + 1]] = w[i + 2]; sampled[w[i + 1]] = w[i + 7];
        } else if (o == 26) op[w[i + 1]] = 26;                                    /* OpTypeSampler */
        else if (o == 32) { op[w[i + 1]] = 32; a[w[i + 1]] = w[i + 3]; }          /* OpTypePointer */
        else if (o == 59 && bind[w[i + 2]]) {                                     /* OpVariable */
            uint32_t k = bind[w[i + 2]] - 1u, t = a[w[i + 1]], sc = w[i + 3];
            VkDescriptorType d;
            if (k >= BIND_N) continue;
            if (sc == 2) d = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            else if (sc == 12) d = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            else if (op[t] == 26) d = VK_DESCRIPTOR_TYPE_SAMPLER;
            else if (a[t] == 5) d = sampled[t] == 1 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                                                    : VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            else d = sampled[t] == 1 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            r->type[k] = d;
            r->uint_tex[k] = d == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && op[b[t]] == 21;
            r->mask |= 1u << k;
        }
    }
    free(op);
}

static Module *module(int id)
{
    Module *m = &V.mod[id];
    EnterCriticalSection(&V.obj_cs);
    if (!m->m) {
        VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = k_vks[id].size;
        ci.pCode = k_vks[id].code;
        reflect(k_vks[id].code, k_vks[id].size / 4u, &m->r);
        if (!ok(vkCreateShaderModule(V.dev, &ci, NULL, &m->m), "vkCreateShaderModule")) m->m = VK_NULL_HANDLE;
    }
    LeaveCriticalSection(&V.obj_cs);
    return m;
}

/* Pipeline-Layout zu den Bindungen von a und b (b NULL: nur a, Compute). */
static PLayout *play(const Refl *a, const Refl *b)
{
    PLayout k, *p = NULL;
    VkDescriptorSetLayoutBinding lb[BIND_N];
    VkDescriptorSetLayoutCreateInfo si = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pi = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    int i, n = 0;
    memset(&k, 0, sizeof(k));
    k.mask = a->mask | (b ? b->mask : 0u);
    k.vs_mask = b ? a->mask : 0xFFFFFFFFu;
    for (i = 0; i < BIND_N; i++)
        if (k.mask >> i & 1u) k.type[i] = (a->mask >> i & 1u) ? a->type[i] : b->type[i];
    EnterCriticalSection(&V.obj_cs);
    for (i = 0; i < V.npls; i++)
        if (V.pls[i].mask == k.mask && V.pls[i].vs_mask == k.vs_mask &&
            memcmp(V.pls[i].type, k.type, sizeof(k.type)) == 0) { p = &V.pls[i]; break; }
    if (!p && V.npls < 64) {
        memset(lb, 0, sizeof(lb));
        for (i = 0; i < BIND_N; i++) {
            if (!(k.mask >> i & 1u)) continue;
            lb[n].binding = (uint32_t)i;
            lb[n].descriptorType = k.type[i];
            lb[n].descriptorCount = 1;
            lb[n].stageFlags = !b ? VK_SHADER_STAGE_COMPUTE_BIT : (a->mask >> i & 1u) ?
                               VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
            n++;
        }
        si.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        si.bindingCount = (uint32_t)n;
        si.pBindings = lb;
        if (ok(vkCreateDescriptorSetLayout(V.dev, &si, NULL, &k.set), "vkCreateDescriptorSetLayout")) {
            pi.setLayoutCount = 1;
            pi.pSetLayouts = &k.set;
            if (ok(vkCreatePipelineLayout(V.dev, &pi, NULL, &k.pl), "vkCreatePipelineLayout")) {
                V.pls[V.npls] = k;
                p = &V.pls[V.npls++];
            }
        }
    }
    LeaveCriticalSection(&V.obj_cs);
    return p;
}

/* ---- Pipelines ---------------------------------------------------------- */
static void spec_info(VkSpecializationInfo *si, VkSpecializationMapEntry e[NSPEC], const Shader *s)
{
    int i;
    for (i = 0; i < NSPEC; i++) { e[i].constantID = (uint32_t)i; e[i].offset = (uint32_t)i * 4u; e[i].size = 4; }
    si->mapEntryCount = (uint32_t)s->nspec;
    si->pMapEntries = e;
    si->dataSize = (size_t)s->nspec * 4u;
    si->pData = s->spec;
}

static const VkBlendFactor k_bf[20] = {
    0, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, 0, 0,
    VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, 0, 0, 0, 0 };
static const VkBlendOp k_bo[6] = { 0, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                                   VK_BLEND_OP_MIN, VK_BLEND_OP_MAX };

static void pipe_build(Pipe *p)
{
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_OP };
    static const struct { VkFormat f; uint32_t off; } attr[9] = {
        { VK_FORMAT_R32G32B32A32_SFLOAT, 0 }, { VK_FORMAT_R32G32B32A32_SFLOAT, 16 },
        { VK_FORMAT_R32G32_SFLOAT, 32 }, { VK_FORMAT_R32G32_SFLOAT, 40 }, { VK_FORMAT_R32G32_SFLOAT, 48 },
        { VK_FORMAT_R32G32B32A32_SFLOAT, 56 }, { VK_FORMAT_R32G32B32A32_SFLOAT, 72 },
        { VK_FORMAT_R32G32B32A32_SFLOAT, 88 }, { VK_FORMAT_R32G32B32A32_SFLOAT, 104 } };
    const PKey *k = &p->k;
    Module *vs = module((int)k->vs), *ps = module(p->ps_id);
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2] = { { 0 }, { 0 } };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendStateCreateInfo bs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkVertexInputBindingDescription vb = { 0, 120, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[9];
    VkSpecializationInfo si;
    VkSpecializationMapEntry se[NSPEC];
    VkFormat cf = (VkFormat)k->cfmt;
    uint32_t i;
    LARGE_INTEGER t0, t1, tf;
    QueryPerformanceCounter(&t0);
    p->p = VK_NULL_HANDLE;
    if (!vs->m || !ps->m || (p->pl = play(&vs->r, &ps->r)) == NULL) goto out;
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs->m;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = ps->m;
    st[0].pName = "main";
    st[1].pName = "main";
    if (p->ps && p->ps->nspec) { spec_info(&si, se, p->ps); st[1].pSpecializationInfo = &si; }
    for (i = 0; i < k->nattr; i++) {
        va[i].location = i; va[i].binding = 0; va[i].format = attr[i].f; va[i].offset = attr[i].off;
    }
    if (k->nattr) {
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &vb;
        vi.vertexAttributeDescriptionCount = k->nattr;
        vi.pVertexAttributeDescriptions = va;
    }
    ia.topology = k->strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = vp.scissorCount = 1;
    rs.depthClampEnable = k->clamp;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ba, 0, sizeof(ba));
    ba.blendEnable = k->blend[0];
    if (ba.blendEnable) {
        ba.srcColorBlendFactor = k_bf[k->blend[1]]; ba.dstColorBlendFactor = k_bf[k->blend[2]];
        ba.colorBlendOp = k_bo[k->blend[3]];
        ba.srcAlphaBlendFactor = k_bf[k->blend[4]]; ba.dstAlphaBlendFactor = k_bf[k->blend[5]];
        ba.alphaBlendOp = k_bo[k->blend[6]];
    }
    ba.colorWriteMask = k->blend[7];
    bs.attachmentCount = cf != VK_FORMAT_UNDEFINED ? 1u : 0u;
    bs.pAttachments = &ba;
    dy.dynamicStateCount = sizeof(dyn) / sizeof(dyn[0]);
    dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = bs.attachmentCount;
    ri.pColorAttachmentFormats = &cf;
    ri.depthAttachmentFormat = (VkFormat)k->dfmt;
    ri.stencilAttachmentFormat = k->dfmt == VK_FORMAT_D24_UNORM_S8_UINT ||
                                 k->dfmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? (VkFormat)k->dfmt : VK_FORMAT_UNDEFINED;
    ci.pNext = &ri;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &bs;
    ci.pDynamicState = &dy;
    ci.layout = p->pl->pl;
    if (!ok(vkCreateGraphicsPipelines(V.dev, V.pc, 1, &ci, NULL, &p->p), "vkCreateGraphicsPipelines"))
        p->p = VK_NULL_HANDLE;
out:
    if (p->ps) { ID3D11PixelShader_Release((ID3D11PixelShader *)p->ps); p->ps = NULL; }
    if (V.log) {
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&tf);
        printf("[vulkan] Pipeline %d: vs %u ps %d.%u mischen %u ziel %u/%u, %.0f ms%s\n", (int)(p - V.pipes),
               k->vs, p->ps_id, k->ps, k->blend[0], k->cfmt, k->dfmt,
               (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)tf.QuadPart, p->sync ? " (gewartet)" : "");
    }
    InterlockedExchange(&p->state, p->p ? 2 : -1);
}

static void cache_save(void)
{
    char tmp[MAX_PATH + 8];
    size_t n = 0;
    void *d;
    FILE *f;
    if (!V.cache[0] || !V.pc_new) return;
    V.pc_new = 0;
    if (vkGetPipelineCacheData(V.dev, V.pc, &n, NULL) != VK_SUCCESS || !n || !(d = malloc(n))) return;
    if (vkGetPipelineCacheData(V.dev, V.pc, &n, d) == VK_SUCCESS) {
        snprintf(tmp, sizeof(tmp), "%s.tmp", V.cache);
        f = fopen(tmp, "wb");
        if (f) {
            int good = fwrite(d, 1, n, f) == n;
            good = fclose(f) == 0 && good;
            if (!good || !MoveFileExA(tmp, V.cache, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
        }
    }
    free(d);
}

static DWORD WINAPI pipe_thread(LPVOID arg)
{
    (void)arg;
    while (!V.stop) {
        int i = -1;
        EnterCriticalSection(&V.pipe_cs);
        if (V.qr != V.qw) i = V.queue[V.qr++ % PIPE_N];
        LeaveCriticalSection(&V.pipe_cs);
        if (i < 0) {
            /* Ruhe: neu Uebersetztes (auch vom Zeichen-Thread) sichern */
            if (WaitForSingleObject(V.ev, V.pc_new ? 2000 : 10000) == WAIT_TIMEOUT && V.pc_new) {
                EnterCriticalSection(&V.save_cs);
                cache_save();
                LeaveCriticalSection(&V.save_cs);
            }
            continue;
        }
        pipe_build(&V.pipes[i]);
        EnterCriticalSection(&V.pipe_cs);
        V.pc_new++;
        LeaveCriticalSection(&V.pipe_cs);
    }
    SetEvent(V.ev);
    return 0;
}

/* Vertex-Shader samt Ersatz fuer den Geometry-Shader. */
static int vs_id(const Ctx *c)
{
    if (!c->gs) return c->vs->id;
    switch (c->vs->id) {
    case VKS_VS: return VKS_VSFILT;
    case VKS_VS_MID: return VKS_VSFILT_MID;
    case VKS_VS_FZ: return VKS_VSFILT_FZ;
    case VKS_VS_FZ_MID: return VKS_VSFILT_FZ_MID;
    default: return c->vs->id;
    }
}

/* mode: 0 = nur nachsehen und nebenher bauen, 1 = notfalls warten */
static Pipe *pipe_get(Ctx *c, int mode)
{
    PKey k;
    uint32_t h = 2166136261u, i;
    const unsigned char *b = (const unsigned char *)&k;
    Pipe *p;
    int build = 0;
    if (!c->vs || !c->ps) return NULL;
    memset(&k, 0, sizeof(k));
    k.vs = (uint32_t)vs_id(c);
    k.ps = c->ps->uid;
    k.nattr = c->il ? (uint32_t)c->il->n : 0u;
    k.cfmt = c->rtv ? (uint32_t)((Tex *)c->rtv->res)->fmt : VK_FORMAT_UNDEFINED;
    k.dfmt = c->dsv ? (uint32_t)((Tex *)c->dsv->res)->fmt : VK_FORMAT_UNDEFINED;
    k.clamp = c->rs && !c->rs->d.DepthClipEnable;
    k.strip = c->topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    k.blend[7] = 15u;
    if (c->bs) {
        const D3D11_RENDER_TARGET_BLEND_DESC *r = &c->bs->rt;
        k.blend[7] = r->RenderTargetWriteMask;
        if (r->BlendEnable) {
            k.blend[0] = 1u; k.blend[1] = r->SrcBlend; k.blend[2] = r->DestBlend; k.blend[3] = r->BlendOp;
            k.blend[4] = r->SrcBlendAlpha; k.blend[5] = r->DestBlendAlpha; k.blend[6] = r->BlendOpAlpha;
        }
    }
    if (V.last && memcmp(&V.last_k, &k, sizeof(k)) == 0) return V.last;
    for (i = 0; i < sizeof(k); i++) h = (h ^ b[i]) * 16777619u;
    EnterCriticalSection(&V.pipe_cs);
    for (i = h % PIPE_N; V.pipes[i].state != 0; i = (i + 1u) % PIPE_N)
        if (V.pipes[i].hash == h && memcmp(&V.pipes[i].k, &k, sizeof(k)) == 0) break;
    p = &V.pipes[i];
    if (p->state == 0) {
        if (V.npipes >= PIPE_N - 64) p = NULL;
        else {
            V.npipes++;
            p->k = k;
            p->hash = h;
            p->ps = c->ps;
            p->ps_id = c->ps->id;
            ID3D11PixelShader_AddRef((ID3D11PixelShader *)c->ps);
            p->state = 1;
            p->sync = mode;
            if (mode) { build = 1; V.pc_new++; }
            else V.queue[V.qw++ % PIPE_N] = (int)i;
        }
    }
    LeaveCriticalSection(&V.pipe_cs);
    if (!p) return NULL;
    if (build) pipe_build(p);
    else if (!mode && p->state == 1) SetEvent(V.ev);
    if (mode) while (p->state == 1) Sleep(1);
    if (p->state != 2) return NULL;
    V.last = p;
    V.last_k = k;
    return p;
}

int vkd_ready(ID3D11DeviceContext *ctx, int sync) { return pipe_get((Ctx *)ctx, sync) != NULL; }

/* ---- Objekte ------------------------------------------------------------ */
static HRESULT STDMETHODCALLTYPE o_query(void *o, REFIID id, void **out)
{
    (void)o; (void)id;
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE o_addref(void *o) { return (ULONG)InterlockedIncrement(&((Obj *)o)->ref); }
static void destroy(Obj *o);
static ULONG STDMETHODCALLTYPE o_release(void *o)
{
    LONG r = InterlockedDecrement(&((Obj *)o)->ref);
    if (r == 0) destroy((Obj *)o);
    return (ULONG)r;
}
#define REF(p) do { if (p) o_addref(p); } while (0)
#define UNREF(p) do { if (p) o_release(p); } while (0)
/* Bindung ersetzen */
#define SET(slot, p) do { void *n_ = (void *)(p); if ((void *)(slot) != n_) { REF(n_); UNREF(slot); (slot) = n_; } } while (0)

typedef struct { void *f[3]; } UnkVtbl;
static const UnkVtbl k_unk = { { (void *)o_query, (void *)o_addref, (void *)o_release } };

static void STDMETHODCALLTYPE tex_getdesc(ID3D11Texture2D *t, D3D11_TEXTURE2D_DESC *d) { *d = ((Tex *)t)->d; }
static const ID3D11Texture2DVtbl k_texv = {
    .QueryInterface = (void *)o_query, .AddRef = (void *)o_addref, .Release = (void *)o_release,
    .GetDesc = tex_getdesc };
static void *STDMETHODCALLTYPE blob_ptr(ID3D10Blob *b) { return ((Blob *)b)->p; }
static SIZE_T STDMETHODCALLTYPE blob_size(ID3D10Blob *b) { return ((Blob *)b)->n; }
static const ID3D10BlobVtbl k_blobv = {
    .QueryInterface = (void *)o_query, .AddRef = (void *)o_addref, .Release = (void *)o_release,
    .GetBufferPointer = blob_ptr, .GetBufferSize = blob_size };

static void *obj_new(size_t n, int kind)
{
    Obj *o = (Obj *)calloc(1, n);
    if (!o) return NULL;
    o->ref = 1;
    o->kind = kind;
    o->vtbl = kind == O_TEX ? (const void *)&k_texv : kind == O_BLOB ? (const void *)&k_blobv
                                                                     : (const void *)&k_unk;
    return o;
}

static void ctx_clear(Ctx *c)
{
    int i;
    SET(c->vs, NULL); SET(c->ps, NULL); SET(c->gs, NULL); SET(c->cs, NULL);
    SET(c->il, NULL); SET(c->vb, NULL); SET(c->rtv, NULL); SET(c->dsv, NULL);
    SET(c->bs, NULL); SET(c->dss, NULL); SET(c->rs, NULL); SET(c->psmp[0], NULL); SET(c->gcb[0], NULL);
    for (i = 0; i < NCB; i++) { SET(c->vcb[i], NULL); SET(c->pcb[i], NULL); SET(c->ccb[i], NULL); }
    for (i = 0; i < NSRV; i++) { SET(c->psrv[i], NULL); SET(c->csrv[i], NULL); }
    for (i = 0; i < NUAV; i++) SET(c->cuav[i], NULL);
    c->topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    c->sref = 0;
    c->bf[0] = c->bf[1] = c->bf[2] = c->bf[3] = 1.0f;
    memset(&c->vp, 0, sizeof(c->vp));
    memset(&c->rc, 0, sizeof(c->rc));
}

static void shutdown_all(void);

static void destroy(Obj *o)
{
    if (!V.alive && o->kind != O_BLOB) { free(o); return; }
    switch (o->kind) {
    case O_BUFFER: {
        Buf *b = (Buf *)o;
        Page *p = b->pages, *n;
        trash_add(G_BUFFER, (uint64_t)b->buf, &b->mem);
        for (; p; p = n) {
            n = p->next;
            trash_add(G_BUFFER, (uint64_t)p->buf, &p->mem);
            free(p->slices);
            free(p);
        }
        break;
    }
    case O_TEX: {
        Tex *t = (Tex *)o;
        if (t->sbuf) trash_add(G_BUFFER, (uint64_t)t->sbuf, &t->mem);
        else if (!t->extern_img) trash_add(G_IMAGE, (uint64_t)t->img, &t->mem);
        free(t->shadow);
        break;
    }
    case O_SRV: case O_RTV: case O_DSV: case O_UAV: {
        View *v = (View *)o;
        if (v->view) trash_add(G_VIEW, (uint64_t)v->view, NULL);
        if (v->bview) trash_add(G_BVIEW, (uint64_t)v->bview, NULL);
        UNREF(v->res);
        break;
    }
    case O_SHADER: trash_add(G_PIPE, (uint64_t)((Shader *)o)->cs, NULL); break;
    case O_SAMPLER: trash_add(G_SAMPLER, (uint64_t)((Sampler *)o)->s, NULL); break;
    case O_CTX: ctx_clear((Ctx *)o); break;
    case O_BLOB: free(((Blob *)o)->p); break;
    case O_DEV: shutdown_all(); break;
    }
    free(o);
}

/* ---- Device ------------------------------------------------------------- */
static VkFormat fmt_vk(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS: return VK_FORMAT_D16_UNORM;
    case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: return VK_FORMAT_D32_SFLOAT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
        return V.d24s8 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static int has_stencil(const Tex *t) { return (t->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0; }

static Slice *slice_new(Buf *b)
{
    VkDeviceSize sz = ((VkDeviceSize)b->d.ByteWidth + 255) & ~(VkDeviceSize)255;
    int i, n = b->nslices == 0 ? 1 : (int)((512ull << 10) / sz);
    Page *p;
    if (n < 1) n = 1;
    if (n > 256) n = 256;
    if (n > 1 && n > b->nslices * 4) n = b->nslices * 4;
    p = (Page *)calloc(1, sizeof(*p));
    if (!p || !(p->slices = (Slice *)calloc((size_t)n, sizeof(Slice)))) { free(p); return NULL; }
    if (!make_buffer(&p->buf, &p->mem, sz * (VkDeviceSize)n,
                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, M_WRITE)) {
        free(p->slices); free(p);
        return NULL;
    }
    p->next = b->pages; b->pages = p;
    b->nslices += n;
    for (i = 0; i < n; i++) {
        Slice *s = &p->slices[i];
        s->buf = p->buf; s->off = sz * (VkDeviceSize)i; s->map = p->mem.map + s->off;
        if (i == 0) continue;
        s->next = b->head; b->head = s;         /* vorn: sofort frei */
        if (!b->tail) b->tail = s;
    }
    return &p->slices[0];
}

static void buf_update(Buf *b, UINT off, const void *p, UINT n)
{
    VkBuffer ub;
    VkDeviceSize uo;
    VkBufferCopy r;
    unsigned char *m = upload(n, &ub, &uo);
    if (!m) return;
    memcpy(m, p, n);
    use_buf(b, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
    barriers();
    end_render();
    r.srcOffset = uo; r.dstOffset = off; r.size = n;
    vkCmdCopyBuffer(cmd(), ub, b->buf, 1, &r);
}

static HRESULT STDMETHODCALLTYPE d_buffer(ID3D11Device *dev, const D3D11_BUFFER_DESC *d,
                                          const D3D11_SUBRESOURCE_DATA *init, ID3D11Buffer **out)
{
    Buf *b = (Buf *)obj_new(sizeof(Buf), O_BUFFER);
    (void)dev;
    *out = NULL;
    if (!b) return E_OUTOFMEMORY;
    b->d = *d;
    b->dynamic = d->Usage == D3D11_USAGE_DYNAMIC;
    if (b->dynamic) {
        if (!(b->cur = slice_new(b))) goto fail;
        if (init) memcpy(b->cur->map, init->pSysMem, d->ByteWidth);
    } else {
        VkBufferUsageFlags u = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (d->BindFlags & D3D11_BIND_CONSTANT_BUFFER) u |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        if (d->BindFlags & D3D11_BIND_SHADER_RESOURCE)
            u |= VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (d->BindFlags & D3D11_BIND_UNORDERED_ACCESS) u |= VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
        if (!make_buffer(&b->buf, &b->mem, (d->ByteWidth + 3u) & ~3u, u, M_GPU)) goto fail;
        if (init) buf_update(b, 0, init->pSysMem, d->ByteWidth);
    }
    *out = (ID3D11Buffer *)b;
    return S_OK;
fail:
    o_release(b);
    return E_OUTOFMEMORY;
}

static void tex_update(Tex *t, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       const unsigned char *p, uint32_t pitch)
{
    VkBuffer ub;
    VkDeviceSize uo;
    VkBufferImageCopy r;
    uint32_t i;
    unsigned char *m = upload((VkDeviceSize)w * h * 4u, &ub, &uo);
    if (!m) return;
    if (pitch == w * 4u) memcpy(m, p, (size_t)w * h * 4u);
    else for (i = 0; i < h; i++) memcpy(m + (size_t)i * w * 4u, p + (size_t)i * pitch, (size_t)w * 4u);
    use_tex(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
    barriers();
    end_render();
    memset(&r, 0, sizeof(r));
    r.bufferOffset = uo;
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.mipLevel = mip;
    r.imageSubresource.layerCount = 1;
    r.imageOffset.x = (int32_t)x; r.imageOffset.y = (int32_t)y;
    r.imageExtent.width = w; r.imageExtent.height = h; r.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cmd(), ub, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
}

static HRESULT STDMETHODCALLTYPE d_tex(ID3D11Device *dev, const D3D11_TEXTURE2D_DESC *d,
                                       const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
    Tex *t = (Tex *)obj_new(sizeof(Tex), O_TEX);
    (void)dev;
    *out = NULL;
    if (!t) return E_OUTOFMEMORY;
    t->d = *d;
    t->fmt = fmt_vk(d->Format);
    t->aspect = t->fmt == VK_FORMAT_D16_UNORM || t->fmt == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT :
                t->fmt == VK_FORMAT_D24_UNORM_S8_UINT || t->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ?
                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    if (t->fmt == VK_FORMAT_UNDEFINED) goto fail;
    if (d->Usage == D3D11_USAGE_STAGING) {
        VkDeviceSize n;
        t->pitch = d->Width * (t->fmt == VK_FORMAT_D16_UNORM ? 2u : 4u);
        n = (VkDeviceSize)((t->pitch * d->Height + 3u) & ~3u) + (has_stencil(t) ? d->Width * d->Height : 0u);
        if (!make_buffer(&t->sbuf, &t->mem, n, VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                         VK_BUFFER_USAGE_TRANSFER_DST_BIT, M_READ)) goto fail;
        if (has_stencil(t) && !(t->shadow = (unsigned char *)calloc(d->Height, t->pitch))) goto fail;
    } else {
        VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        VkMemoryRequirements rq;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = t->fmt;
        ci.extent.width = d->Width; ci.extent.height = d->Height; ci.extent.depth = 1;
        ci.mipLevels = d->MipLevels ? d->MipLevels : 1u;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (d->BindFlags & D3D11_BIND_SHADER_RESOURCE) ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (d->BindFlags & D3D11_BIND_UNORDERED_ACCESS) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (d->BindFlags & D3D11_BIND_RENDER_TARGET) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (d->BindFlags & D3D11_BIND_DEPTH_STENCIL) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!ok(vkCreateImage(V.dev, &ci, NULL, &t->img), "vkCreateImage")) { t->img = VK_NULL_HANDLE; goto fail; }
        vkGetImageMemoryRequirements(V.dev, t->img, &rq);
        if (!mem_alloc(&t->mem, rq, M_GPU, 1) ||
            !ok(vkBindImageMemory(V.dev, t->img, t->mem.b->mem, t->mem.off), "vkBindImageMemory")) goto fail;
        t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (init) tex_update(t, 0, 0, 0, d->Width, d->Height, (const unsigned char *)init->pSysMem, init->SysMemPitch);
    }
    *out = (ID3D11Texture2D *)t;
    return S_OK;
fail:
    o_release(t);
    return E_OUTOFMEMORY;
}

/* Sicht auf eine Textur: aspect 0 = alles, mips 0 = alle. */
static View *view_tex(Tex *t, int kind, VkImageAspectFlags aspect, uint32_t mips, int stencil_g)
{
    VkImageViewCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    View *v = (View *)obj_new(sizeof(View), kind);
    if (!v) return NULL;
    ci.image = t->img;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ci.format = t->fmt;
    ci.subresourceRange.aspectMask = aspect ? aspect : t->aspect;
    ci.subresourceRange.levelCount = mips ? mips : VK_REMAINING_MIP_LEVELS;
    ci.subresourceRange.layerCount = 1;
    if (stencil_g) ci.components.g = VK_COMPONENT_SWIZZLE_R;    /* D3D: Stencil in G */
    if (!ok(vkCreateImageView(V.dev, &ci, NULL, &v->view), "vkCreateImageView")) {
        v->view = VK_NULL_HANDLE;
        o_release(v);
        return NULL;
    }
    v->res = &t->o;
    REF(t);
    return v;
}

static View *view_buf(Buf *b, int kind, DXGI_FORMAT f, UINT n, int raw)
{
    View *v = (View *)obj_new(sizeof(View), kind);
    if (!v) return NULL;
    v->raw = raw;
    if (!raw) {
        VkBufferViewCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };
        ci.buffer = b->buf;
        ci.format = fmt_vk(f);
        ci.range = (VkDeviceSize)n * 8u;        /* R32G32_FLOAT und R16G16B16A16_FLOAT */
        if (!ok(vkCreateBufferView(V.dev, &ci, NULL, &v->bview), "vkCreateBufferView")) {
            v->bview = VK_NULL_HANDLE;
            o_release(v);
            return NULL;
        }
    }
    v->res = &b->o;
    REF(b);
    return v;
}

static HRESULT STDMETHODCALLTYPE d_srv(ID3D11Device *dev, ID3D11Resource *r,
                                       const D3D11_SHADER_RESOURCE_VIEW_DESC *d, ID3D11ShaderResourceView **out)
{
    View *v;
    (void)dev;
    if (((Obj *)r)->kind == O_BUFFER) {
        int raw = d->ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX;
        v = view_buf((Buf *)r, O_SRV, d->Format, raw ? 0 : d->Buffer.NumElements, raw);
    } else {
        Tex *t = (Tex *)r;
        int st = d && d->Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        v = view_tex(t, O_SRV, st ? VK_IMAGE_ASPECT_STENCIL_BIT :
                     (t->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0, 0, st);
    }
    *out = (ID3D11ShaderResourceView *)v;
    return v ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE d_rtv(ID3D11Device *dev, ID3D11Resource *r,
                                       const D3D11_RENDER_TARGET_VIEW_DESC *d, ID3D11RenderTargetView **out)
{
    (void)dev; (void)d;
    *out = (ID3D11RenderTargetView *)view_tex((Tex *)r, O_RTV, 0, 1, 0);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE d_dsv(ID3D11Device *dev, ID3D11Resource *r,
                                       const D3D11_DEPTH_STENCIL_VIEW_DESC *d, ID3D11DepthStencilView **out)
{
    (void)dev; (void)d;
    *out = (ID3D11DepthStencilView *)view_tex((Tex *)r, O_DSV, 0, 1, 0);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE d_uav(ID3D11Device *dev, ID3D11Resource *r,
                                       const D3D11_UNORDERED_ACCESS_VIEW_DESC *d, ID3D11UnorderedAccessView **out)
{
    (void)dev;
    *out = (ID3D11UnorderedAccessView *)(((Obj *)r)->kind == O_BUFFER
        ? view_buf((Buf *)r, O_UAV, d->Format, d->Buffer.NumElements, 0)
        : view_tex((Tex *)r, O_UAV, 0, 1, 0));
    return *out ? S_OK : E_OUTOFMEMORY;
}

/* Shader: der "Bytecode" ist nur eine Kennung (vkd_compile). */
#define CODE_MAGIC 0x48534B56u
typedef struct { uint32_t magic; int32_t id; } Code;

static HRESULT shader_new(const void *p, SIZE_T n, Shader **out)
{
    const Code *k = (const Code *)p;
    Shader *s;
    *out = NULL;
    if (n != sizeof(Code) || k->magic != CODE_MAGIC) return E_INVALIDARG;
    s = (Shader *)obj_new(sizeof(Shader), O_SHADER);
    if (!s) return E_OUTOFMEMORY;
    s->id = k->id;
    s->uid = (uint32_t)InterlockedIncrement(&V.uid);
    *out = s;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE d_vs(ID3D11Device *d, const void *p, SIZE_T n, ID3D11ClassLinkage *l,
                                      ID3D11VertexShader **o) { (void)d; (void)l; return shader_new(p, n, (Shader **)o); }
static HRESULT STDMETHODCALLTYPE d_ps(ID3D11Device *d, const void *p, SIZE_T n, ID3D11ClassLinkage *l,
                                      ID3D11PixelShader **o) { (void)d; (void)l; return shader_new(p, n, (Shader **)o); }
static HRESULT STDMETHODCALLTYPE d_gs(ID3D11Device *d, const void *p, SIZE_T n, ID3D11ClassLinkage *l,
                                      ID3D11GeometryShader **o) { (void)d; (void)l; return shader_new(p, n, (Shader **)o); }
static HRESULT STDMETHODCALLTYPE d_cs(ID3D11Device *d, const void *p, SIZE_T n, ID3D11ClassLinkage *l,
                                      ID3D11ComputeShader **o)
{
    Shader *s;
    Module *m;
    PLayout *pl;
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    HRESULT hr = shader_new(p, n, &s);
    (void)d; (void)l;
    *o = NULL;
    if (FAILED(hr)) return hr;
    m = module(s->id);
    pl = play(&m->r, NULL);
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m->m;
    ci.stage.pName = "main";
    if (pl) ci.layout = pl->pl;
    if (!pl || !m->m || !ok(vkCreateComputePipelines(V.dev, V.pc, 1, &ci, NULL, &s->cs), "vkCreateComputePipelines")) {
        s->cs = VK_NULL_HANDLE;
        o_release(s);
        return E_FAIL;
    }
    *o = (ID3D11ComputeShader *)s;
    return S_OK;
}

HRESULT vkd_create_spec(ID3D11Device *dev, const uint32_t w[NSPEC], int filt, int fixz, ID3D11PixelShader **ps)
{
    Code k = { CODE_MAGIC, filt ? (fixz ? VKS_PS_SPEC_FILT_FZ : VKS_PS_SPEC_FILT)
                                : (fixz ? VKS_PS_SPEC_FZ : VKS_PS_SPEC) };
    Shader *s;
    HRESULT hr = shader_new(&k, sizeof(k), &s);
    (void)dev;
    if (SUCCEEDED(hr)) { s->nspec = NSPEC; memcpy(s->spec, w, sizeof(s->spec)); }
    *ps = (ID3D11PixelShader *)s;
    return hr;
}

static Blob *blob_new(const void *p, size_t n)
{
    Blob *b = (Blob *)obj_new(sizeof(Blob), O_BLOB);
    if (!b) return NULL;
    b->p = (unsigned char *)malloc(n);
    if (!b->p) { free(b); return NULL; }
    memcpy(b->p, p, n);
    b->n = n;
    return b;
}

static int def(const D3D_SHADER_MACRO *d, const char *name)
{
    for (; d && d->Name; d++) if (strcmp(d->Name, name) == 0) return atoi(d->Definition ? d->Definition : "1");
    return 0;
}

HRESULT WINAPI vkd_compile(LPCVOID src, SIZE_T len, LPCSTR name, const D3D_SHADER_MACRO *defs,
                           ID3DInclude *inc, LPCSTR entry, LPCSTR target, UINT f1, UINT f2,
                           ID3DBlob **code, ID3DBlob **err)
{
    static const struct { const char *e; int id; } names[] = {
        { "FsVS", VKS_FSVS }, { "UpPS", VKS_UPPS }, { "UpDPS", VKS_UPDPS }, { "UpSPS", VKS_UPSPS },
        { "DtPS", VKS_DTPS }, { "OvPS", VKS_OVPS }, { "AaPS", VKS_AAPS }, { "QuadVS", VKS_QUADVS },
        { "QuadPS", VKS_QUADPS }, { "Head", VKS_HEAD }, { "Mid", VKS_MID }, { "GSMain", -1 } };
    const unsigned char *s = (const unsigned char *)src;
    uint64_t h = 0xCBF29CE484222325ull;
    Code k = { CODE_MAGIC, -2 };
    size_t i;
    int fz = def(defs, "HW_FIXZ");
    (void)name; (void)inc; (void)target; (void)f1; (void)f2;
    if (err) *err = NULL;
    *code = NULL;
    for (i = 0; i < len; i++) h = (h ^ s[i]) * 0x100000001B3ull;
    if (h != VKS_SRC_PICA && h != VKS_SRC_UTIL && h != VKS_SRC_PRESENT && h != VKS_SRC_UPSCALE) {
        static const char m[] = "vk_spirv.h passt nicht zum Shader-Quelltext (tools/vk_shaders.py)";
        fprintf(stderr, "[vulkan] %s: %s\n", entry, m);
        if (err) *err = (ID3DBlob *)blob_new(m, sizeof(m));
        return E_FAIL;
    }
    if (strcmp(entry, "VSMain") == 0) k.id = fz ? VKS_VS_FZ : VKS_VS;
    else if (strcmp(entry, "VSMid") == 0) k.id = fz ? VKS_VS_FZ_MID : VKS_VS_MID;
    else if (strcmp(entry, "PSMain") == 0) k.id = def(defs, "HW_TEXFILTER") ? VKS_PS_FILT : VKS_PS;
    else if (strcmp(entry, "Tail") == 0) k.id = def(defs, "OG") == 12 ? VKS_TAIL12 : VKS_TAIL4;
    else for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(names[i].e, entry) == 0) k.id = names[i].id;
    if (k.id == -2) return E_FAIL;
    *code = (ID3DBlob *)blob_new(&k, sizeof(k));
    return *code ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE d_layout(ID3D11Device *d, const D3D11_INPUT_ELEMENT_DESC *e, UINT n,
                                          const void *p, SIZE_T sz, ID3D11InputLayout **out)
{
    /* Es gibt nur HwVertex (120 Bytes), mit 7 oder 9 Feldern (pipe_build). */
    Layout *l = (Layout *)obj_new(sizeof(Layout), O_LAYOUT);
    (void)d; (void)e; (void)p; (void)sz;
    if (l) l->n = (int)n;
    *out = (ID3D11InputLayout *)l;
    return l ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE d_blend(ID3D11Device *d, const D3D11_BLEND_DESC *b, ID3D11BlendState **out)
{
    Blend *o = (Blend *)obj_new(sizeof(Blend), O_BLEND);
    (void)d;
    if (o) o->rt = b->RenderTarget[0];
    *out = (ID3D11BlendState *)o;
    return o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE d_depth(ID3D11Device *d, const D3D11_DEPTH_STENCIL_DESC *s,
                                         ID3D11DepthStencilState **out)
{
    Depth *o = (Depth *)obj_new(sizeof(Depth), O_DEPTH);
    (void)d;
    if (o) o->d = *s;
    *out = (ID3D11DepthStencilState *)o;
    return o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE d_raster(ID3D11Device *d, const D3D11_RASTERIZER_DESC *r,
                                          ID3D11RasterizerState **out)
{
    Raster *o = (Raster *)obj_new(sizeof(Raster), O_RASTER);
    (void)d;
    if (o) o->d = *r;
    *out = (ID3D11RasterizerState *)o;
    return o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE d_sampler(ID3D11Device *d, const D3D11_SAMPLER_DESC *s, ID3D11SamplerState **out)
{
    Sampler *o = (Sampler *)obj_new(sizeof(Sampler), O_SAMPLER);
    VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    (void)d;
    *out = NULL;
    if (!o) return E_OUTOFMEMORY;
    ci.magFilter = ci.minFilter = s->Filter == D3D11_FILTER_MIN_MAG_MIP_POINT ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.mipmapMode = s->Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                                 : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = ci.addressModeV = ci.addressModeW = s->AddressU == D3D11_TEXTURE_ADDRESS_WRAP
        ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.maxLod = s->MaxLOD > 1000.0f ? VK_LOD_CLAMP_NONE : s->MaxLOD;
    ci.minLod = s->MinLOD < 0.0f ? 0.0f : s->MinLOD;
    if (!ok(vkCreateSampler(V.dev, &ci, NULL, &o->s), "vkCreateSampler")) { o->s = VK_NULL_HANDLE; o_release(o); return E_FAIL; }
    *out = (ID3D11SamplerState *)o;
    return S_OK;
}

static Ctx *ctx_new(void);
static HRESULT STDMETHODCALLTYPE d_deferred(ID3D11Device *d, UINT f, ID3D11DeviceContext **out)
{
    (void)d; (void)f;
    *out = (ID3D11DeviceContext *)ctx_new();
    return *out ? S_OK : E_OUTOFMEMORY;
}

static const ID3D11DeviceVtbl k_devv = {
    .QueryInterface = (void *)o_query, .AddRef = (void *)o_addref, .Release = (void *)o_release,
    .CreateBuffer = d_buffer, .CreateTexture2D = d_tex, .CreateShaderResourceView = d_srv,
    .CreateUnorderedAccessView = d_uav, .CreateRenderTargetView = d_rtv, .CreateDepthStencilView = d_dsv,
    .CreateInputLayout = d_layout, .CreateVertexShader = d_vs, .CreateGeometryShader = d_gs,
    .CreatePixelShader = d_ps, .CreateComputeShader = d_cs, .CreateBlendState = d_blend,
    .CreateDepthStencilState = d_depth, .CreateRasterizerState = d_raster, .CreateSamplerState = d_sampler,
    .CreateDeferredContext = d_deferred };

/* ---- Context: Bindungen ------------------------------------------------- */
#define CTX(p) ((Ctx *)(p))
#define VOIDM static void STDMETHODCALLTYPE
VOIDM c_vscb(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11Buffer *const *b)
{ UINT i; for (i = 0; i < n && s + i < NCB; i++) SET(CTX(c)->vcb[s + i], b[i]); }
VOIDM c_pscb(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11Buffer *const *b)
{ UINT i; for (i = 0; i < n && s + i < NCB; i++) SET(CTX(c)->pcb[s + i], b[i]); }
VOIDM c_cscb(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11Buffer *const *b)
{ UINT i; for (i = 0; i < n && s + i < NCB; i++) SET(CTX(c)->ccb[s + i], b[i]); }
VOIDM c_gscb(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11Buffer *const *b)
{ if (s == 0 && n) SET(CTX(c)->gcb[0], b[0]); }
VOIDM c_pssrv(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11ShaderResourceView *const *v)
{ UINT i; for (i = 0; i < n && s + i < NSRV; i++) SET(CTX(c)->psrv[s + i], v[i]); }
VOIDM c_cssrv(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11ShaderResourceView *const *v)
{ UINT i; for (i = 0; i < n && s + i < NSRV; i++) SET(CTX(c)->csrv[s + i], v[i]); }
VOIDM c_csuav(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11UnorderedAccessView *const *v, const UINT *k)
{ UINT i; (void)k; for (i = 0; i < n && s + i < NUAV; i++) SET(CTX(c)->cuav[s + i], v[i]); }
VOIDM c_pssmp(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11SamplerState *const *v)
{ if (s == 0 && n) SET(CTX(c)->psmp[0], v[0]); }
VOIDM c_vs(ID3D11DeviceContext *c, ID3D11VertexShader *s, ID3D11ClassInstance *const *i, UINT n)
{ (void)i; (void)n; SET(CTX(c)->vs, s); }
VOIDM c_ps(ID3D11DeviceContext *c, ID3D11PixelShader *s, ID3D11ClassInstance *const *i, UINT n)
{ (void)i; (void)n; SET(CTX(c)->ps, s); }
VOIDM c_gs(ID3D11DeviceContext *c, ID3D11GeometryShader *s, ID3D11ClassInstance *const *i, UINT n)
{ (void)i; (void)n; SET(CTX(c)->gs, s); }
VOIDM c_cs(ID3D11DeviceContext *c, ID3D11ComputeShader *s, ID3D11ClassInstance *const *i, UINT n)
{ (void)i; (void)n; SET(CTX(c)->cs, s); }
VOIDM c_il(ID3D11DeviceContext *c, ID3D11InputLayout *l) { SET(CTX(c)->il, l); }
VOIDM c_vb(ID3D11DeviceContext *c, UINT s, UINT n, ID3D11Buffer *const *b, const UINT *st, const UINT *of)
{ if (s || !n) return; SET(CTX(c)->vb, b[0]); CTX(c)->vb_stride = st[0]; CTX(c)->vb_off = of[0]; }
VOIDM c_topo(ID3D11DeviceContext *c, D3D11_PRIMITIVE_TOPOLOGY t) { CTX(c)->topo = t; }
VOIDM c_om(ID3D11DeviceContext *c, UINT n, ID3D11RenderTargetView *const *r, ID3D11DepthStencilView *d)
{ SET(CTX(c)->rtv, n && r ? r[0] : NULL); SET(CTX(c)->dsv, d); }
VOIDM c_bs(ID3D11DeviceContext *c, ID3D11BlendState *b, const FLOAT f[4], UINT m)
{
    int i;
    (void)m;
    SET(CTX(c)->bs, b);
    for (i = 0; i < 4; i++) CTX(c)->bf[i] = f ? f[i] : 1.0f;
}
VOIDM c_dss(ID3D11DeviceContext *c, ID3D11DepthStencilState *d, UINT r) { SET(CTX(c)->dss, d); CTX(c)->sref = r; }
VOIDM c_rs(ID3D11DeviceContext *c, ID3D11RasterizerState *r) { SET(CTX(c)->rs, r); }
VOIDM c_vp(ID3D11DeviceContext *c, UINT n, const D3D11_VIEWPORT *v) { if (n) CTX(c)->vp = v[0]; }
VOIDM c_rc(ID3D11DeviceContext *c, UINT n, const D3D11_RECT *r) { if (n) CTX(c)->rc = r[0]; }

/* ---- Context: Zeichnen -------------------------------------------------- */
typedef struct {
    VkWriteDescriptorSet w[BIND_N];
    union { VkDescriptorBufferInfo b; VkDescriptorImageInfo i; VkBufferView v; } u[BIND_N];
    int n;
} Desc;

static void desc_add(Desc *d, int bind, VkDescriptorType t)
{
    VkWriteDescriptorSet *w = &d->w[d->n];
    memset(w, 0, sizeof(*w));
    w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w->dstBinding = (uint32_t)bind;
    w->descriptorCount = 1;
    w->descriptorType = t;
    w->pBufferInfo = &d->u[d->n].b;
    w->pImageInfo = &d->u[d->n].i;
    w->pTexelBufferView = &d->u[d->n].v;
    d->n++;
}

static void buf_at(Buf *b, VkBuffer *vb, VkDeviceSize *off)
{
    if (b->dynamic) { b->cur->last = V.serial; *vb = b->cur->buf; *off = b->cur->off; }
    else { *vb = b->buf; *off = 0; }
}

static void desc_buf(Desc *d, int bind, VkDescriptorType t, Buf *b, VkPipelineStageFlags2 st)
{
    VkDescriptorBufferInfo *i = &d->u[d->n].b;
    if (!b) b = V.zero;
    use_buf(b, st, t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ? VK_ACCESS_2_UNIFORM_READ_BIT
                                                          : VK_ACCESS_2_SHADER_STORAGE_READ_BIT, 0);
    buf_at(b, &i->buffer, &i->offset);
    i->range = b->d.ByteWidth;
    desc_add(d, bind, t);
}

static void desc_srv(Desc *d, int bind, const Refl *r, View *v, VkPipelineStageFlags2 st, const View *rtv, const View *dsv)
{
    VkDescriptorType t = r->type[bind];
    /* Wie D3D11: ein gerade gebundenes Ziel liest sich als 0. */
    if (v && ((rtv && rtv->res == v->res) || (dsv && dsv->res == v->res))) v = NULL;
    if (t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
        desc_buf(d, bind, t, v ? (Buf *)v->res : NULL, st);
    } else if (t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) {
        if (v) use_buf((Buf *)v->res, st, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0);
        d->u[d->n].v = v ? v->bview : V.zero_view;
        desc_add(d, bind, t);
    } else {
        Tex *x;
        VkImageLayout l;
        if (!v || v->res->kind != O_TEX) v = r->uint_tex[bind] ? V.v_uzero : V.v_black;
        x = (Tex *)v->res;
        l = x->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                   : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        use_tex(x, l, st, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0);
        d->u[d->n].i.sampler = VK_NULL_HANDLE;
        d->u[d->n].i.imageView = v->view;
        d->u[d->n].i.imageLayout = l;
        desc_add(d, bind, t);
    }
}

static void render_begin(Ctx *c)
{
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    Tex *ct = c->rtv ? (Tex *)c->rtv->res : NULL, *dt = c->dsv ? (Tex *)c->dsv->res : NULL;
    VkImageView cv = c->rtv ? c->rtv->view : VK_NULL_HANDLE, dv = c->dsv ? c->dsv->view : VK_NULL_HANDLE;
    if (V.nib == 0 && V.nbb == 0 && V.rendering && V.r_col == cv && V.r_dep == dv) return;
    if (ct) use_tex(ct, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, 1);
    if (dt) use_tex(dt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, 1);
    cmd();
    barriers();
    end_render();
    ri.layerCount = 1;
    ri.renderArea.extent.width = ct ? ct->d.Width : dt ? dt->d.Width : 1u;
    ri.renderArea.extent.height = ct ? ct->d.Height : dt ? dt->d.Height : 1u;
    if (ct && dt) {
        if (dt->d.Width < ri.renderArea.extent.width) ri.renderArea.extent.width = dt->d.Width;
        if (dt->d.Height < ri.renderArea.extent.height) ri.renderArea.extent.height = dt->d.Height;
    }
    if (ct) {
        ca.imageView = cv;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
    }
    if (dt) {
        da.imageView = dv;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pDepthAttachment = &da;
        if (has_stencil(dt)) ri.pStencilAttachment = &da;
    }
    vkCmdBeginRendering(V.cb, &ri);
    V.rendering = 1;
    V.r_col = cv;
    V.r_dep = dv;
}

static const VkCompareOp k_cmp[9] = { VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL,
    VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL,
    VK_COMPARE_OP_ALWAYS };
static const VkStencilOp k_sop[9] = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
    VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT,
    VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP };

static void dyn_set(Ctx *c)
{
    Dyn d;
    const Dyn *o = &V.dyn;
    VkCommandBuffer cb = V.cb;
    int all = !V.dyn_ok;
    uint32_t w = c->rtv ? ((Tex *)c->rtv->res)->d.Width : c->dsv ? ((Tex *)c->dsv->res)->d.Width : 1u;
    uint32_t h = c->rtv ? ((Tex *)c->rtv->res)->d.Height : c->dsv ? ((Tex *)c->dsv->res)->d.Height : 1u;
    memset(&d, 0, sizeof(d));
    /* D3D: y nach oben; negative Hoehe dreht genau das um */
    d.vp.x = c->vp.TopLeftX;
    d.vp.y = c->vp.TopLeftY + c->vp.Height;
    d.vp.width = c->vp.Width > 0.0f ? c->vp.Width : 1.0f;
    d.vp.height = -c->vp.Height;
    d.vp.minDepth = c->vp.MinDepth;
    d.vp.maxDepth = c->vp.MaxDepth;
    if (c->rs && c->rs->d.ScissorEnable) {
        LONG x0 = c->rc.left > 0 ? c->rc.left : 0, y0 = c->rc.top > 0 ? c->rc.top : 0;
        d.rc.offset.x = (int32_t)x0;
        d.rc.offset.y = (int32_t)y0;
        d.rc.extent.width = c->rc.right > x0 ? (uint32_t)(c->rc.right - x0) : 0u;
        d.rc.extent.height = c->rc.bottom > y0 ? (uint32_t)(c->rc.bottom - y0) : 0u;
    } else {
        d.rc.extent.width = w;
        d.rc.extent.height = h;
    }
    d.topo = c->topo == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                                                               : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    d.dc = VK_COMPARE_OP_ALWAYS;
    if (c->dss && c->dsv) {
        const D3D11_DEPTH_STENCIL_DESC *s = &c->dss->d;
        d.dt = s->DepthEnable != 0;
        d.dw = s->DepthEnable && s->DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
        d.dc = k_cmp[s->DepthFunc];
        d.se = s->StencilEnable && has_stencil((Tex *)c->dsv->res);
        if (d.se) {
            d.fail = k_sop[s->FrontFace.StencilFailOp]; d.zfail = k_sop[s->FrontFace.StencilDepthFailOp];
            d.pass = k_sop[s->FrontFace.StencilPassOp]; d.sfn = k_cmp[s->FrontFace.StencilFunc];
            d.rmask = s->StencilReadMask; d.wmask = s->StencilWriteMask; d.sref = c->sref;
        }
    }
    memcpy(d.bf, c->bf, sizeof(d.bf));
    if (all || memcmp(&d.vp, &o->vp, sizeof(d.vp))) vkCmdSetViewport(cb, 0, 1, &d.vp);
    if (all || memcmp(&d.rc, &o->rc, sizeof(d.rc))) vkCmdSetScissor(cb, 0, 1, &d.rc);
    if (all || d.topo != o->topo) vkCmdSetPrimitiveTopology(cb, (VkPrimitiveTopology)d.topo);
    if (all || d.dt != o->dt) vkCmdSetDepthTestEnable(cb, d.dt);
    if (all || d.dw != o->dw) vkCmdSetDepthWriteEnable(cb, d.dw);
    if (all || d.dc != o->dc) vkCmdSetDepthCompareOp(cb, (VkCompareOp)d.dc);
    if (all || d.se != o->se) vkCmdSetStencilTestEnable(cb, d.se);
    if (all || d.fail != o->fail || d.zfail != o->zfail || d.pass != o->pass || d.sfn != o->sfn)
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, (VkStencilOp)d.fail, (VkStencilOp)d.pass,
                          (VkStencilOp)d.zfail, (VkCompareOp)d.sfn);
    if (all || d.rmask != o->rmask) vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.rmask);
    if (all || d.wmask != o->wmask) vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.wmask);
    if (all || d.sref != o->sref) vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.sref);
    if (all || memcmp(d.bf, o->bf, sizeof(d.bf))) vkCmdSetBlendConstants(cb, d.bf);
    V.dyn = d;
    V.dyn_ok = 1;
}

VOIDM c_draw(ID3D11DeviceContext *ctx, UINT n, UINT start)
{
    Ctx *c = CTX(ctx);
    Pipe *p;
    Desc d;
    const Refl *vr, *pr;
    const VkPipelineStageFlags2 vst = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, pst = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    uint32_t m;
    int b;
    if (V.lost || n == 0u || c->vp.Height <= 0.0f) return;
    p = pipe_get(c, 1);
    if (!p) return;
    vr = &V.mod[p->k.vs].r;
    pr = &V.mod[p->ps_id].r;
    cmd();
    d.n = 0;
    for (m = vr->mask, b = 0; m; m >>= 1, b++) {
        if (!(m & 1u)) continue;
        if (b == BIND_VS_VB) desc_buf(&d, b, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, c->vb, vst);
        else desc_buf(&d, b, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, b == 0 && c->gs ? c->gcb[0] : c->vcb[b - BIND_VS_B], vst);
    }
    for (m = pr->mask, b = 0; m; m >>= 1, b++) {
        if (!(m & 1u)) continue;
        if (b >= BIND_PS_S) {
            d.u[d.n].i.sampler = c->psmp[0] ? c->psmp[0]->s : V.smp->s;
            desc_add(&d, b, VK_DESCRIPTOR_TYPE_SAMPLER);
        } else if (b >= BIND_PS_T) desc_srv(&d, b, pr, c->psrv[b - BIND_PS_T], pst, c->rtv, c->dsv);
        else desc_buf(&d, b, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, c->pcb[b - BIND_PS_B], pst);
    }
    render_begin(c);
    if (V.b_pipe != p->p) { vkCmdBindPipeline(V.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->p); V.b_pipe = p->p; }
    dyn_set(c);
    if (d.n) vkCmdPushDescriptorSetKHR(V.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pl->pl, 0, (uint32_t)d.n, d.w);
    if (c->il && c->vb) {
        VkBuffer vb;
        VkDeviceSize off;
        buf_at(c->vb, &vb, &off);
        off += c->vb_off;
        vkCmdBindVertexBuffers(V.cb, 0, 1, &vb, &off);
    }
    vkCmdDraw(V.cb, n, 1, start, 0);
}

VOIDM c_dispatch(ID3D11DeviceContext *ctx, UINT x, UINT y, UINT z)
{
    Ctx *c = CTX(ctx);
    const VkPipelineStageFlags2 st = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const Refl *r;
    PLayout *pl;
    Desc d;
    uint32_t m;
    int b;
    if (V.lost || !c->cs || !c->cs->cs) return;
    r = &V.mod[c->cs->id].r;
    pl = play(r, NULL);
    cmd();
    end_render();
    d.n = 0;
    for (m = r->mask, b = 0; m; m >>= 1, b++) {
        if (!(m & 1u)) continue;
        if (b < BIND_CS_T) desc_buf(&d, b, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, c->ccb[b], st);
        else if (b < BIND_CS_U) desc_srv(&d, b, r, c->csrv[b - BIND_CS_T], st, NULL, NULL);
        else {
            View *v = c->cuav[b - BIND_CS_U];
            if (r->type[b] == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
                if (v) use_buf((Buf *)v->res, st, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 1);
                d.u[d.n].v = v ? v->bview : V.zero_view;
            } else {
                /* Ohne Ziel (der Shader schreibt dort dann auch nicht) ein Platzhalter */
                if (!v) v = V.v_black;
                use_tex((Tex *)v->res, VK_IMAGE_LAYOUT_GENERAL, st, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 1);
                d.u[d.n].i.imageView = v->view;
                d.u[d.n].i.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                d.u[d.n].i.sampler = VK_NULL_HANDLE;
            }
            desc_add(&d, b, r->type[b]);
        }
    }
    barriers();
    vkCmdBindPipeline(V.cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->cs->cs);
    vkCmdPushDescriptorSetKHR(V.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl->pl, 0, (uint32_t)d.n, d.w);
    vkCmdDispatch(V.cb, x, y, z);
}

/* ---- Context: Kopieren, Loeschen, Map ----------------------------------- */
static VkExtent3D ext(uint32_t w, uint32_t h) { VkExtent3D e; e.width = w; e.height = h; e.depth = 1; return e; }

/* Bild <-> Staging-Puffer */
static void copy_stage(Tex *t, Tex *s, int to_stage)
{
    VkBufferImageCopy r[2];
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    uint32_t n = 1;
    memset(r, 0, sizeof(r));
    r[0].imageSubresource.aspectMask = t->aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT;
    r[0].imageSubresource.layerCount = 1;
    r[0].imageExtent = ext(t->d.Width, t->d.Height);
    if (has_stencil(t)) {
        r[1] = r[0];
        r[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        r[1].bufferOffset = (s->pitch * s->d.Height + 3u) & ~3u;
        n = 2;
    }
    if (to_stage) {
        use_tex(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, 0);
        cmd();
        barriers();
        end_render();
        vkCmdCopyImageToBuffer(V.cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->sbuf, n, r);
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_COPY_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(V.cb, &di);
    } else {
        use_tex(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
        cmd();
        barriers();
        end_render();
        vkCmdCopyBufferToImage(V.cb, s->sbuf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, r);
    }
    s->last = V.serial;
}

static void copy_image(Tex *d, Tex *s, uint32_t dx, uint32_t dy, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h)
{
    VkImageCopy r;
    if (w == 0u || h == 0u) return;
    use_tex(s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, 0);
    use_tex(d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
    cmd();
    barriers();
    end_render();
    memset(&r, 0, sizeof(r));
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = s->aspect;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.srcOffset.x = (int32_t)sx; r.srcOffset.y = (int32_t)sy;
    r.dstOffset.x = (int32_t)dx; r.dstOffset.y = (int32_t)dy;
    r.extent = ext(w, h);
    vkCmdCopyImage(V.cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
}

VOIDM c_copy(ID3D11DeviceContext *c, ID3D11Resource *dst, ID3D11Resource *src)
{
    Tex *d = (Tex *)dst, *s = (Tex *)src;
    (void)c;
    if (V.lost || d->o.kind != O_TEX || s->o.kind != O_TEX) return;
    if (d->sbuf) copy_stage(s, d, 1);
    else if (s->sbuf) copy_stage(d, s, 0);
    else copy_image(d, s, 0, 0, 0, 0, s->d.Width, s->d.Height);
}

VOIDM c_copyreg(ID3D11DeviceContext *c, ID3D11Resource *dst, UINT ds, UINT x, UINT y, UINT z,
                ID3D11Resource *src, UINT ss, const D3D11_BOX *b)
{
    Tex *d = (Tex *)dst, *s = (Tex *)src;
    uint32_t r, t;
    (void)c; (void)ds; (void)z; (void)ss;
    if (V.lost) return;
    r = b->right < s->d.Width ? b->right : s->d.Width;
    t = b->bottom < s->d.Height ? b->bottom : s->d.Height;
    if (r <= b->left || t <= b->top || x >= d->d.Width || y >= d->d.Height) return;
    if (r - b->left > d->d.Width - x) r = b->left + d->d.Width - x;
    if (t - b->top > d->d.Height - y) t = b->top + d->d.Height - y;
    copy_image(d, s, x, y, b->left, b->top, r - b->left, t - b->top);
}

VOIDM c_update(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub, const D3D11_BOX *b, const void *p,
               UINT pitch, UINT depth)
{
    (void)c; (void)depth;
    if (V.lost) return;
    if (((Obj *)r)->kind == O_BUFFER) {
        Buf *u = (Buf *)r;
        UINT o = b ? b->left : 0u, n = b ? b->right - b->left : u->d.ByteWidth;
        if (n && !u->dynamic) buf_update(u, o, p, n);
    } else {
        Tex *t = (Tex *)r;
        if (b) tex_update(t, sub, b->left, b->top, b->right - b->left, b->bottom - b->top,
                          (const unsigned char *)p, pitch);
        else tex_update(t, sub, 0, 0, t->d.Width, t->d.Height, (const unsigned char *)p, pitch);
    }
}

VOIDM c_clearrtv(ID3D11DeviceContext *c, ID3D11RenderTargetView *rtv, const FLOAT col[4])
{
    Tex *t = (Tex *)((View *)rtv)->res;
    VkClearColorValue v;
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    (void)c;
    if (V.lost) return;
    memcpy(v.float32, col, sizeof(v.float32));
    use_tex(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
    cmd();
    barriers();
    end_render();
    vkCmdClearColorImage(V.cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
}

VOIDM c_cleardsv(ID3D11DeviceContext *c, ID3D11DepthStencilView *dsv, UINT fl, FLOAT z, UINT8 s)
{
    Tex *t = (Tex *)((View *)dsv)->res;
    VkClearDepthStencilValue v = { z, s };
    VkImageSubresourceRange r = { 0, 0, 1, 0, 1 };
    (void)c;
    if (V.lost) return;
    if (fl & D3D11_CLEAR_DEPTH) r.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if ((fl & D3D11_CLEAR_STENCIL) && has_stencil(t)) r.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    use_tex(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
    cmd();
    barriers();
    end_render();
    vkCmdClearDepthStencilImage(V.cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
}

VOIDM c_mips(ID3D11DeviceContext *c, ID3D11ShaderResourceView *srv)
{
    Tex *t = (Tex *)((View *)srv)->res;
    uint32_t i, w = t->d.Width, h = t->d.Height;
    (void)c;
    if (V.lost) return;
    use_tex(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
    cmd();
    barriers();
    end_render();
    for (i = 0; i < t->d.MipLevels; i++) {
        VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        VkImageBlit r;
        /* Stufe i ist fertig: ab hier Quelle */
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t->img;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.baseMipLevel = i;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(V.cb, &di);
        if (i + 1u == t->d.MipLevels) break;
        memset(&r, 0, sizeof(r));
        r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.srcSubresource.mipLevel = i;
        r.dstSubresource.mipLevel = i + 1u;
        r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
        r.srcOffsets[1].x = (int32_t)w; r.srcOffsets[1].y = (int32_t)h; r.srcOffsets[1].z = 1;
        w = w > 1u ? w / 2u : 1u;
        h = h > 1u ? h / 2u : 1u;
        r.dstOffsets[1].x = (int32_t)w; r.dstOffsets[1].y = (int32_t)h; r.dstOffsets[1].z = 1;
        vkCmdBlitImage(V.cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_LINEAR);
    }
    t->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    t->st = VK_PIPELINE_STAGE_2_BLIT_BIT;
    t->ac = VK_ACCESS_2_TRANSFER_READ_BIT;
    t->wr = 0;
}

static HRESULT STDMETHODCALLTYPE c_map(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub, D3D11_MAP mode,
                                       UINT fl, D3D11_MAPPED_SUBRESOURCE *m)
{
    (void)c; (void)sub; (void)fl;
    memset(m, 0, sizeof(*m));
    if (V.lost) return E_FAIL;
    if (((Obj *)r)->kind == O_BUFFER) {
        Buf *b = (Buf *)r;
        if (!b->dynamic) return E_INVALIDARG;
        if (mode == D3D11_MAP_WRITE_DISCARD && b->cur->last != 0u) {
            Slice *s = b->cur, *n = b->head;
            if (n && n->last > V.done) poll_done();
            if (n && n->last <= V.done) {
                b->head = n->next;
                if (!b->head) b->tail = NULL;
            } else if (!(n = slice_new(b))) return E_OUTOFMEMORY;
            s->next = NULL;
            if (b->tail) b->tail->next = s; else b->head = s;
            b->tail = s;
            n->last = 0;
            b->cur = n;
        }
        m->pData = b->cur->map;
        m->RowPitch = b->d.ByteWidth;
        return S_OK;
    } else {
        Tex *t = (Tex *)r;
        if (!t->sbuf) {                         /* dynamische Textur (hw_present: Kanvasbild) */
            if (!t->shadow && !(t->shadow = (unsigned char *)calloc(t->d.Height, (size_t)t->d.Width * 4u)))
                return E_OUTOFMEMORY;
            m->pData = t->shadow;
            m->RowPitch = t->d.Width * 4u;
            return S_OK;
        }
        if (t->last == V.serial) submit();
        if (!wait_serial(t->last)) return E_FAIL;
        t->map_mode = mode;
        m->RowPitch = t->pitch;
        m->pData = t->mem.map;
        if (t->shadow) {                        /* D24S8 zusammensetzen */
            size_t i, n = (size_t)t->d.Width * t->d.Height;
            if (mode != D3D11_MAP_WRITE) {
                const uint32_t *z = (const uint32_t *)t->mem.map;
                const unsigned char *s = t->mem.map + ((t->pitch * t->d.Height + 3u) & ~3u);
                uint32_t *o = (uint32_t *)t->shadow;
                if (t->fmt == VK_FORMAT_D24_UNORM_S8_UINT)
                    for (i = 0; i < n; i++) o[i] = (z[i] & 0xFFFFFFu) | (uint32_t)s[i] << 24;
                else
                    for (i = 0; i < n; i++) {
                        float f;
                        memcpy(&f, &z[i], 4);
                        o[i] = (uint32_t)((double)f * 16777215.0 + 0.5) | (uint32_t)s[i] << 24;
                    }
            }
            m->pData = t->shadow;
        }
        return S_OK;
    }
}

VOIDM c_unmap(ID3D11DeviceContext *c, ID3D11Resource *r, UINT sub)
{
    Tex *t = (Tex *)r;
    size_t i, n;
    (void)c; (void)sub;
    if (t->o.kind != O_TEX || V.lost) return;
    if (!t->sbuf) {
        tex_update(t, 0, 0, 0, t->d.Width, t->d.Height, t->shadow, t->d.Width * 4u);
        return;
    }
    if (!t->shadow || t->map_mode == D3D11_MAP_READ) return;
    n = (size_t)t->d.Width * t->d.Height;
    {
        const uint32_t *o = (const uint32_t *)t->shadow;
        uint32_t *z = (uint32_t *)t->mem.map;
        unsigned char *s = t->mem.map + ((t->pitch * t->d.Height + 3u) & ~3u);
        for (i = 0; i < n; i++) {
            s[i] = (unsigned char)(o[i] >> 24);
            if (t->fmt == VK_FORMAT_D24_UNORM_S8_UINT) z[i] = o[i] & 0xFFFFFFu;
            else {
                float f = (float)(o[i] & 0xFFFFFFu) / 16777215.0f;
                memcpy(&z[i], &f, 4);
            }
        }
    }
}

VOIDM c_flush(ID3D11DeviceContext *c) { (void)c; if (!V.lost) submit(); }

static HRESULT STDMETHODCALLTYPE c_finish(ID3D11DeviceContext *c, BOOL restore, ID3D11CommandList **out)
{
    /* Die Befehle stehen schon im gemeinsamen Befehlspuffer. */
    if (!restore) ctx_clear(CTX(c));
    *out = (ID3D11CommandList *)obj_new(sizeof(Obj), O_LIST);
    return *out ? S_OK : E_OUTOFMEMORY;
}
VOIDM c_execute(ID3D11DeviceContext *c, ID3D11CommandList *l, BOOL r) { (void)c; (void)l; (void)r; }

static const ID3D11DeviceContextVtbl k_ctxv = {
    .QueryInterface = (void *)o_query, .AddRef = (void *)o_addref, .Release = (void *)o_release,
    .VSSetConstantBuffers = c_vscb, .PSSetShaderResources = c_pssrv, .PSSetShader = c_ps, .PSSetSamplers = c_pssmp,
    .VSSetShader = c_vs, .Draw = c_draw, .Map = c_map, .Unmap = c_unmap, .PSSetConstantBuffers = c_pscb,
    .IASetInputLayout = c_il, .IASetVertexBuffers = c_vb, .GSSetConstantBuffers = c_gscb, .GSSetShader = c_gs,
    .IASetPrimitiveTopology = c_topo, .OMSetRenderTargets = c_om, .OMSetBlendState = c_bs,
    .OMSetDepthStencilState = c_dss, .Dispatch = c_dispatch, .RSSetState = c_rs, .RSSetViewports = c_vp,
    .RSSetScissorRects = c_rc, .CopySubresourceRegion = c_copyreg, .CopyResource = c_copy,
    .UpdateSubresource = c_update, .ClearRenderTargetView = c_clearrtv, .ClearDepthStencilView = c_cleardsv,
    .GenerateMips = c_mips, .ExecuteCommandList = c_execute, .CSSetShaderResources = c_cssrv,
    .CSSetUnorderedAccessViews = c_csuav, .CSSetShader = c_cs, .CSSetConstantBuffers = c_cscb,
    .Flush = c_flush, .FinishCommandList = c_finish };

static Ctx *ctx_new(void)
{
    Ctx *c = (Ctx *)obj_new(sizeof(Ctx), O_CTX);
    if (!c) return NULL;
    c->o.vtbl = &k_ctxv;
    ctx_clear(c);
    return c;
}

/* ---- Aufbau ------------------------------------------------------------- */
static VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
    VkDebugUtilsMessageTypeFlagsEXT type, const VkDebugUtilsMessengerCallbackDataEXT *d, void *u)
{
    static volatile LONG n;
    (void)type; (void)u;
    /* PSMain schreibt SV_Target1 auch ohne zweites Ziel (wie bei D3D11) */
    if (strstr(d->pMessage, "SV_Target1") && strstr(d->pMessage, "unused")) return VK_FALSE;
    if (InterlockedIncrement(&n) <= 200)
        fprintf(stderr, "[vulkan] %s: %s\n", sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "FEHLER" : "Warnung",
                d->pMessage);
    return VK_FALSE;
}

/* Mac: Vulkan ist dort MoltenVK. Erst neben dem Programm, dann Homebrew; der
 * Weg geht an SDL weiter, damit beide dieselbe Bibliothek nehmen. HLE_VKLIB
 * setzt einen anderen (z. B. libvulkan.1.dylib des Vulkan SDK). */
static HMODULE load_vulkan(void)
{
#ifdef __APPLE__
    static const char *const names[] = { "libMoltenVK.dylib", "libvulkan.1.dylib" };
    static const char *const dirs[] = { "", "/opt/homebrew/lib/", "/usr/local/lib/" };
    static char path[MAX_PATH * 2];
    const char *e = getenv("HLE_VKLIB");
    char exe[MAX_PATH], *s;
    size_t i, k;
    HMODULE m;
    /* Metal darf sonst Gleitkommaregeln lockern; die Shader rechnen genau. */
    setenv("MVK_CONFIG_FAST_MATH_ENABLED", "0", 0);
    setenv("MVK_CONFIG_LOG_LEVEL", "1", 0);     /* Fehler; 2 auch Warnungen, die sind harmlos und viele */
    vk_lib_path = path;
    if (e && *e) { snprintf(path, sizeof(path), "%s", e); return LoadLibraryA(path); }
    if (!GetModuleFileNameA(NULL, exe, MAX_PATH)) exe[0] = 0;
    for (s = exe; *s; s++) if (*s == '\\') *s = '/';
    if ((s = strrchr(exe, '/')) != NULL) s[1] = 0;
    for (i = 0; i < 3; i++)
        for (k = 0; k < 2; k++) {
            snprintf(path, sizeof(path), "%s%s", i == 0 ? exe : dirs[i], names[k]);
            if ((m = LoadLibraryA(path)) != NULL) return m;
        }
    vk_lib_path = NULL;
    fprintf(stderr, "[vulkan] MoltenVK nicht gefunden (brew install molten-vk)\n");
    return NULL;
#else
    return LoadLibraryA(VK_DLL);
#endif
}

/* Vulkan auf einer anderen Schnittstelle (MoltenVK) meldet, was ihr fehlt.
 * Aus vulkan_beta.h; alles Vorhandene einschalten. */
#define PORT_ENUM_EXT "VK_KHR_portability_enumeration"
#define PORT_SUBSET_EXT "VK_KHR_portability_subset"
typedef struct { VkStructureType sType; void *pNext; VkBool32 f[15]; } PortFeatures;
#define PORT_FEATURES_TYPE ((VkStructureType)1000163000)
#define PORT_SWIZZLE 3          /* imageViewFormatSwizzle */

static int has_ext(const VkExtensionProperties *x, uint32_t n, const char *name)
{
    uint32_t i;
    for (i = 0; i < n; i++) if (strcmp(x[i].extensionName, name) == 0) return 1;
    return 0;
}

static int load_instance(void)
{
    static const char *layer = "VK_LAYER_KHRONOS_validation";
    const char *exts[12] = { VK_KHR_SURFACE_EXTENSION_NAME };
    uint32_t nx = 1;
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkDebugUtilsMessengerCreateInfoEXT dc = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
    uint32_t ver = VK_API_VERSION_1_0;
    const char *e = getenv("HLE_VKVALID");      /* Pruefschicht des Vulkan SDK */
    V.dll = load_vulkan();
    if (!V.dll) return 0;
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(V.dll, "vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr) return 0;
#define G(N) vk##N = (PFN_vk##N)(void *)vkGetInstanceProcAddr(NULL, "vk" #N);
    VK_GLOBAL(G)
#undef G
    if (!vkCreateInstance || !vkEnumerateInstanceVersion) return 0;
    vkEnumerateInstanceVersion(&ver);
    if (ver < VK_API_VERSION_1_3) { fprintf(stderr, "[vulkan] Vulkan 1.3 noetig\n"); return 0; }
    ai.pApplicationName = "3ds-recomp-core";
    ai.apiVersion = VK_API_VERSION_1_3;
    ci.pApplicationInfo = &ai;
#ifdef _WIN32
    exts[nx++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#else
    if (vk_exts_fn) {
        uint32_t i, k = 0;
        const char *const *x = vk_exts_fn(&k);
        for (i = 0; x && i < k && nx < 11; i++) if (strcmp(x[i], exts[0]) != 0) exts[nx++] = x[i];
    }
#endif
    {
        uint32_t n = 0;
        VkExtensionProperties *x;
        vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
        x = (VkExtensionProperties *)calloc(n + 1u, sizeof(*x));
        if (x) vkEnumerateInstanceExtensionProperties(NULL, &n, x);
        if (x && nx < 11 && has_ext(x, n, PORT_ENUM_EXT)) {     /* sonst verschweigt der Lader solche Treiber */
            uint32_t i;
            for (i = 0; i < nx && strcmp(exts[i], PORT_ENUM_EXT) != 0; i++) {}
            if (i == nx) exts[nx++] = PORT_ENUM_EXT;
            ci.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
        free(x);
    }
    ci.enabledExtensionCount = nx;
    ci.ppEnabledExtensionNames = exts;
    V.valid = e && *e && *e != '0';
    if (V.valid) {
        ci.enabledLayerCount = 1;
        ci.ppEnabledLayerNames = &layer;
        exts[nx++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        ci.enabledExtensionCount = nx;
        dc.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        dc.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
        dc.pfnUserCallback = on_message;
        ci.pNext = &dc;
    }
    if (!ok(vkCreateInstance(&ci, NULL, &V.inst), "vkCreateInstance")) { V.inst = VK_NULL_HANDLE; return 0; }
#define G(N) if (!(vk##N = (PFN_vk##N)(void *)vkGetInstanceProcAddr(V.inst, "vk" #N))) \
        { fprintf(stderr, "[vulkan] vk" #N " fehlt\n"); return 0; }
    VK_INST(G)
#undef G
    if (V.valid) {
        PFN_vkCreateDebugUtilsMessengerEXT f = (PFN_vkCreateDebugUtilsMessengerEXT)(void *)
            vkGetInstanceProcAddr(V.inst, "vkCreateDebugUtilsMessengerEXT");
        dc.pNext = NULL;
        if (f) f(V.inst, &dc, NULL, &V.msg);
        printf("[vulkan] Pruefschicht aktiv\n");
    }
    return 1;
}

static int pick_device(void)
{
    VkPhysicalDevice pd[16];
    uint32_t n = 16, i, j, best = 0;
    if (vkEnumeratePhysicalDevices(V.inst, &n, pd) < 0) return 0;
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        VkQueueFamilyProperties q[16];
        VkExtensionProperties *x;
        uint32_t nq = 16, nx = 0, score, fam = 99, push, port;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &nq, q);
        for (j = 0; j < nq && fam == 99; j++)
            if ((q[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (q[j].queueFlags & VK_QUEUE_COMPUTE_BIT)) fam = j;
        if (fam == 99) continue;
        vkEnumerateDeviceExtensionProperties(pd[i], NULL, &nx, NULL);
        x = (VkExtensionProperties *)calloc(nx + 1u, sizeof(*x));
        if (!x) return 0;
        vkEnumerateDeviceExtensionProperties(pd[i], NULL, &nx, x);
        push = (uint32_t)has_ext(x, nx, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
        port = (uint32_t)has_ext(x, nx, PORT_SUBSET_EXT);
        free(x);
        if (!push) continue;
        score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4u :
                p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3u : 2u;
        if (score > best) { best = score; V.pd = pd[i]; V.props = p; V.qf = fam; V.port = (int)port; }
    }
    if (!best) fprintf(stderr, "[vulkan] keine passende Grafikkarte (Vulkan 1.3 mit push_descriptor)\n");
    return best != 0;
}

static int make_device(void)
{
    static const float prio = 1.0f;
    const char *exts[3] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, PORT_SUBSET_EXT };
    PortFeatures pf = { PORT_FEATURES_TYPE };
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo ci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkPhysicalDeviceFeatures2 have = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan12Features h12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features h13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceFeatures2 f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkFormatProperties fp;
    have.pNext = &h12; h12.pNext = &h13;
    if (V.port) h13.pNext = &pf;
    vkGetPhysicalDeviceFeatures2(V.pd, &have);
    if (V.port && !pf.f[PORT_SWIZZLE])
        fprintf(stderr, "[vulkan] %s: Stencil laesst sich nicht lesen\n", V.props.deviceName);
    if (!h13.dynamicRendering || !h13.synchronization2 || !h12.timelineSemaphore || !have.features.depthClamp) {
        fprintf(stderr, "[vulkan] %s: noetige Funktionen fehlen\n", V.props.deviceName);
        return 0;
    }
    f.pNext = &f12; f12.pNext = &f13;
    if (V.port) { pf.pNext = NULL; f13.pNext = &pf; }   /* so wie gemeldet */
    f.features.robustBufferAccess = have.features.robustBufferAccess;
    f.features.depthClamp = VK_TRUE;
    f.features.shaderStorageImageExtendedFormats = have.features.shaderStorageImageExtendedFormats;
    f12.timelineSemaphore = VK_TRUE;
    f12.scalarBlockLayout = h12.scalarBlockLayout;
    f12.uniformBufferStandardLayout = h12.uniformBufferStandardLayout;
    f13.dynamicRendering = f13.synchronization2 = VK_TRUE;
    f13.robustImageAccess = h13.robustImageAccess;
    f13.shaderDemoteToHelperInvocation = h13.shaderDemoteToHelperInvocation;
    f13.maintenance4 = h13.maintenance4;
    qi.queueFamilyIndex = V.qf;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    ci.pNext = &f;
    ci.queueCreateInfoCount = 1;
    ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = V.port ? 3u : 2u;
    ci.ppEnabledExtensionNames = exts;
    if (!ok(vkCreateDevice(V.pd, &ci, NULL, &V.dev), "vkCreateDevice")) { V.dev = VK_NULL_HANDLE; return 0; }
#define G(N) if (!(vk##N = (PFN_vk##N)(void *)vkGetDeviceProcAddr(V.dev, "vk" #N))) \
        { fprintf(stderr, "[vulkan] vk" #N " fehlt\n"); return 0; }
    VK_DEV(G)
#undef G
    vkGetDeviceQueue(V.dev, V.qf, 0, &V.q);
    vkGetPhysicalDeviceMemoryProperties(V.pd, &V.mp);
    vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
    V.d24s8 = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    if (getenv("HLE_VKNO24")) V.d24s8 = 0;      /* Test: wie auf AMD und Apple */
    return 1;
}

static int make_common(void)
{
    VkSemaphoreTypeCreateInfo st = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkPipelineCacheCreateInfo pi = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    D3D11_TEXTURE2D_DESC td;
    D3D11_BUFFER_DESC bd;
    D3D11_SUBRESOURCE_DATA sd;
    static const unsigned char zeros[4096];
    void *data = NULL;
    FILE *f;
    int i;
    st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    si.pNext = &st;
    if (!ok(vkCreateSemaphore(V.dev, &si, NULL, &V.tl), "vkCreateSemaphore")) return 0;
    V.serial = 1;
    for (i = 0; i < FRAME_N; i++) {
        VkCommandPoolCreateInfo ci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        ci.queueFamilyIndex = V.qf;
        if (!ok(vkCreateCommandPool(V.dev, &ci, NULL, &V.frame[i].pool), "vkCreateCommandPool")) return 0;
        ai.commandPool = V.frame[i].pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (!ok(vkAllocateCommandBuffers(V.dev, &ai, &V.frame[i].cb), "vkAllocateCommandBuffers")) return 0;
    }
    if (V.cache[0] && (f = fopen(V.cache, "rb")) != NULL) {
        long n = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : 0;
        if (n > 0 && fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)n)) != NULL &&
            fread(data, 1, (size_t)n, f) == (size_t)n) { pi.pInitialData = data; pi.initialDataSize = (size_t)n; }
        fclose(f);
    }
    if (vkCreatePipelineCache(V.dev, &pi, NULL, &V.pc) != VK_SUCCESS) {
        pi.pInitialData = NULL; pi.initialDataSize = 0;
        if (!ok(vkCreatePipelineCache(V.dev, &pi, NULL, &V.pc), "vkCreatePipelineCache")) { free(data); return 0; }
    }
    free(data);
    /* Platzhalter fuer leere Plaetze */
    memset(&td, 0, sizeof(td));
    td.Width = td.Height = 1; td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    memset(&sd, 0, sizeof(sd));
    sd.pSysMem = zeros;
    sd.SysMemPitch = 4;
    if (FAILED(d_tex(NULL, &td, &sd, (ID3D11Texture2D **)&V.black)) ||
        !(V.v_black = view_tex(V.black, O_SRV, 0, 0, 0))) return 0;
    {
        /* ganzzahlig (Stencil): ein 1x1-Tiefenbild */
        VkClearDepthStencilValue z = { 0.0f, 0 };
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
        td.Format = DXGI_FORMAT_R24G8_TYPELESS;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
        if (FAILED(d_tex(NULL, &td, NULL, (ID3D11Texture2D **)&V.uzero)) ||
            !(V.v_uzero = view_tex(V.uzero, O_SRV, VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1))) return 0;
        use_tex(V.uzero, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, 1);
        barriers();
        vkCmdClearDepthStencilImage(cmd(), V.uzero->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
    }
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = sizeof(zeros);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(d_buffer(NULL, &bd, &sd, (ID3D11Buffer **)&V.zero))) return 0;
    {
        VkBufferViewCreateInfo vi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };
        vi.buffer = V.zero->buf;
        vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        vi.range = sizeof(zeros);
        if (!ok(vkCreateBufferView(V.dev, &vi, NULL, &V.zero_view), "vkCreateBufferView")) return 0;
    }
    {
        D3D11_SAMPLER_DESC s;
        memset(&s, 0, sizeof(s));
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        s.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        if (FAILED(d_sampler(NULL, &s, (ID3D11SamplerState **)&V.smp))) return 0;
    }
    V.ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    for (i = 0; i < 3; i++) {
        V.thr[i] = CreateThread(NULL, 0, pipe_thread, NULL, 0, NULL);
        if (V.thr[i]) SetThreadPriority(V.thr[i], THREAD_PRIORITY_BELOW_NORMAL);
    }
    return 1;
}

static void shutdown_all(void)
{
    int i;
    Chunk *c, *n;
    if (V.dev) {
        V.stop = 1;
        if (V.ev) SetEvent(V.ev);
        for (i = 0; i < 3; i++)
            if (V.thr[i]) { WaitForSingleObject(V.thr[i], INFINITE); CloseHandle(V.thr[i]); }
        if (V.ev) CloseHandle(V.ev);
        if (V.pc) cache_save();
        if (vkDeviceWaitIdle) {
            if (V.cb && !V.lost) submit();
            vkDeviceWaitIdle(V.dev);
        }
        UNREF(V.v_black); UNREF(V.v_uzero); UNREF(V.black); UNREF(V.uzero); UNREF(V.zero);
        UNREF(V.smp);
        if (V.zero_view) vkDestroyBufferView(V.dev, V.zero_view, NULL);
        for (i = 0; i < PIPE_N; i++) {
            if (V.pipes[i].p) vkDestroyPipeline(V.dev, V.pipes[i].p, NULL);
            if (V.pipes[i].ps) UNREF(V.pipes[i].ps);
        }
        V.done = ~0ull;
        trash_collect();
        for (i = 0; i < V.npls; i++) {
            vkDestroyPipelineLayout(V.dev, V.pls[i].pl, NULL);
            vkDestroyDescriptorSetLayout(V.dev, V.pls[i].set, NULL);
        }
        for (i = 0; i < VKS_COUNT; i++) if (V.mod[i].m) vkDestroyShaderModule(V.dev, V.mod[i].m, NULL);
        if (V.up) { V.up->next = V.up_free; V.up_free = V.up; }
        for (c = V.up_free; c; c = n) {
            n = c->next;
            vkDestroyBuffer(V.dev, c->buf, NULL);
            mem_free(&c->mem);
            free(c);
        }
        if (V.pc) vkDestroyPipelineCache(V.dev, V.pc, NULL);
        for (i = 0; i < FRAME_N; i++) if (V.frame[i].pool) vkDestroyCommandPool(V.dev, V.frame[i].pool, NULL);
        if (V.tl) vkDestroySemaphore(V.dev, V.tl, NULL);
        if (V.valid && V.blocks) fprintf(stderr, "[vulkan] %llu MB nicht freigegeben\n", V.mem_total >> 20);
        while (V.blocks) {
            Block *b = V.blocks;
            V.blocks = b->next;
            vkFreeMemory(V.dev, b->mem, NULL);
            free(b);
        }
        if (vkDestroyDevice) vkDestroyDevice(V.dev, NULL);
    }
    if (V.msg) {
        PFN_vkDestroyDebugUtilsMessengerEXT f = (PFN_vkDestroyDebugUtilsMessengerEXT)(void *)
            vkGetInstanceProcAddr(V.inst, "vkDestroyDebugUtilsMessengerEXT");
        if (f) f(V.inst, V.msg, NULL);
    }
    if (V.inst && vkDestroyInstance) vkDestroyInstance(V.inst, NULL);
    if (V.dll) FreeLibrary(V.dll);
    free(V.trash);
    DeleteCriticalSection(&V.mem_cs);
    DeleteCriticalSection(&V.obj_cs);
    DeleteCriticalSection(&V.pipe_cs);
    DeleteCriticalSection(&V.save_cs);
    memset(&V, 0, sizeof(V));
}

int vkd_create(ID3D11Device **dev, ID3D11DeviceContext **ctx, const char *cache_dir)
{
    Obj *d;
    if (V.alive) return 0;
    memset(&V, 0, sizeof(V));
    InitializeCriticalSection(&V.mem_cs);
    InitializeCriticalSection(&V.obj_cs);
    InitializeCriticalSection(&V.pipe_cs);
    InitializeCriticalSection(&V.save_cs);
    if (cache_dir) snprintf(V.cache, sizeof(V.cache), "%s\\vk-pipelines.bin", cache_dir);
    if (!load_instance() || !pick_device() || !make_device()) { shutdown_all(); return 0; }
    V.alive = 1;
    V.log = getenv("HLE_VKLOG") != NULL;
    if (!make_common()) { shutdown_all(); return 0; }
    d = (Obj *)obj_new(sizeof(Obj), O_DEV);
    V.imm = ctx_new();
    if (!d || !V.imm) { free(d); free(V.imm); shutdown_all(); return 0; }
    d->vtbl = &k_devv;
    V.device = (ID3D11Device *)d;
    *dev = V.device;
    *ctx = (ID3D11DeviceContext *)V.imm;
    return 1;
}

/* ---- Fensterausgabe ------------------------------------------------------ */
static void chain_drop(VkdChain *c)
{
    int i;
    submit();
    vkQueueWaitIdle(V.q);
    poll_done();
    for (i = 0; i < c->n; i++) {
        UNREF(c->rtv[i]); UNREF(c->img[i]);
        if (c->done[i]) vkDestroySemaphore(V.dev, c->done[i], NULL);
        c->rtv[i] = NULL; c->img[i] = NULL; c->done[i] = VK_NULL_HANDLE;
    }
    trash_collect();
    if (c->sc) vkDestroySwapchainKHR(V.dev, c->sc, NULL);
    c->sc = VK_NULL_HANDLE;
    c->n = 0;
    c->have = 0;
}

static int chain_ok(VkdChain *c, VkResult r, const char *what)
{
    if (r == VK_ERROR_SURFACE_LOST_KHR) c->dead = 1;
    return ok(r, what);
}

static int chain_make(VkdChain *c, int w, int h)
{
    VkSurfaceCapabilitiesKHR cap;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkSurfaceFormatKHR fm[64];
    VkPresentModeKHR pm[16];
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkImage img[8];
    uint32_t nf = 64, np = 16, n = 8, i;
    chain_drop(c);
    if (!chain_ok(c, vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.pd, c->surf, &cap), "Fensterflaeche")) return 0;
    c->w = w; c->h = h;
    if (cap.currentExtent.width != 0xFFFFFFFFu) { w = (int)cap.currentExtent.width; h = (int)cap.currentExtent.height; }
    if (w <= 0 || h <= 0) return 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, c->surf, &nf, fm);
    vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, c->surf, &np, pm);
    if (nf == 0u) return 0;
    ci.imageFormat = fm[0].format;
    ci.imageColorSpace = fm[0].colorSpace;
    for (i = 0; i < nf; i++)
        if (fm[i].format == VK_FORMAT_B8G8R8A8_UNORM || fm[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            ci.imageFormat = fm[i].format;
            ci.imageColorSpace = fm[i].colorSpace;
            break;
        }
    /* Wie DXGI ohne Warten: immer das neueste Bild, ohne Zerreissen */
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    for (i = 0; i < np; i++) if (pm[i] == VK_PRESENT_MODE_MAILBOX_KHR) ci.presentMode = pm[i];
#ifdef __APPLE__
    /* MAILBOX kennt der Mac nicht. IMMEDIATE wartet auch nicht, und im
       Fenster setzt macOS das Bild ohnehin ohne Zerreissen zusammen. */
    for (i = 0; i < np; i++) if (pm[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) ci.presentMode = pm[i];
#endif
    ci.surface = c->surf;
    ci.minImageCount = cap.minImageCount + 1u > 3u ? cap.minImageCount + 1u : 3u;
    if (cap.maxImageCount && ci.minImageCount > cap.maxImageCount) ci.minImageCount = cap.maxImageCount;
    ci.imageExtent.width = (uint32_t)w;
    ci.imageExtent.height = (uint32_t)h;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.preTransform = cap.currentTransform;
    ci.compositeAlpha = (cap.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.clipped = VK_TRUE;
    if (!chain_ok(c, vkCreateSwapchainKHR(V.dev, &ci, NULL, &c->sc), "vkCreateSwapchainKHR")) { c->sc = VK_NULL_HANDLE; return 0; }
    if (vkGetSwapchainImagesKHR(V.dev, c->sc, &n, img) < 0) return 0;
    c->n = (int)n; c->fmt = ci.imageFormat;
    for (i = 0; i < n; i++) {
        Tex *t = (Tex *)obj_new(sizeof(Tex), O_TEX);
        if (!t) return 0;
        t->d.Width = (UINT)w; t->d.Height = (UINT)h; t->d.MipLevels = 1;
        t->fmt = ci.imageFormat;
        t->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        t->img = img[i];
        t->extern_img = 1;
        c->img[i] = t;
        c->rtv[i] = view_tex(t, O_RTV, 0, 1, 0);
        if (!c->rtv[i] || vkCreateSemaphore(V.dev, &si, NULL, &c->done[i]) != VK_SUCCESS) return 0;
    }
    return 1;
}

VkdChain *vkd_chain_create(void *hwnd)
{
    VkSemaphoreCreateInfo se = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkdChain *c = (VkdChain *)calloc(1, sizeof(*c));
    VkBool32 can = VK_FALSE;
    int i;
    if (!c) return NULL;
    c->hwnd = (HWND)hwnd;
#ifdef _WIN32
    {
        VkWin32SurfaceCreateInfoKHR si = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        si.hinstance = GetModuleHandleA(NULL);
        si.hwnd = c->hwnd;
        if (!ok(vkCreateWin32SurfaceKHR(V.inst, &si, NULL, &c->surf), "vkCreateWin32SurfaceKHR")) { free(c); return NULL; }
    }
#else
    {
        uint64_t s = 0;
        if (!vk_surface_fn || !vk_surface_fn((void *)V.inst, hwnd, &s)) { free(c); return NULL; }
        memcpy(&c->surf, &s, sizeof(s));
    }
#endif
    vkGetPhysicalDeviceSurfaceSupportKHR(V.pd, V.qf, c->surf, &can);
    for (i = 0; i < 9; i++) vkCreateSemaphore(V.dev, &se, NULL, &c->acq[i]);
    if (!can) { vkd_chain_destroy(c); return NULL; }
    return c;
}

ID3D11RenderTargetView *vkd_chain_begin(VkdChain *c, int w, int h, int *again)
{
    VkResult r;
    int k;
    *again = 0;
    if (V.lost) return NULL;
    if (c->have && c->w == w && c->h == h) return (ID3D11RenderTargetView *)c->rtv[c->cur];
    if (!c->sc || c->w != w || c->h != h) {
        if (!chain_make(c, w, h)) return NULL;
    }
    k = c->acq_i;
    if (c->acq_serial[k] > V.done) { poll_done(); if (c->acq_serial[k] > V.done) { *again = 1; return NULL; } }
    r = vkAcquireNextImageKHR(V.dev, c->sc, 0, c->acq[k], VK_NULL_HANDLE, &c->cur);
    if (r == VK_NOT_READY || r == VK_TIMEOUT) { *again = 1; return NULL; }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { chain_drop(c); *again = 1; return NULL; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { chain_ok(c, r, "vkAcquireNextImageKHR"); return NULL; }
    submit();                           /* nur die Ausgabe wartet auf das Fensterbild */
    c->acq_i = (k + 1) % 9;
    c->acq_serial[k] = V.serial;
    V.wait_sem = c->acq[k];
    c->have = 1;
    {
        Tex *t = c->img[c->cur];        /* Inhalt egal, wird geloescht */
        t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        t->st = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        t->ac = 0;
        t->wr = 0;
    }
    return (ID3D11RenderTargetView *)c->rtv[c->cur];
}

int vkd_chain_present(VkdChain *c)
{
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    VkResult r;
    if (!c->have || V.lost) return 0;
    c->have = 0;
    use_tex(c->img[c->cur], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, 0);
    V.sig_sem = c->done[c->cur];
    submit();
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &c->done[c->cur];
    pi.swapchainCount = 1;
    pi.pSwapchains = &c->sc;
    pi.pImageIndices = &c->cur;
    r = vkQueuePresentKHR(V.q, &pi);
    if (r == VK_ERROR_SURFACE_LOST_KHR) c->dead = 1;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { chain_drop(c); return 1; }
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

int vkd_chain_dead(const VkdChain *c) { return c->dead; }
int vkd_lost(void) { return V.lost; }

void vkd_chain_destroy(VkdChain *c)
{
    int i;
    if (!c) return;
    chain_drop(c);
    for (i = 0; i < 9; i++) if (c->acq[i]) vkDestroySemaphore(V.dev, c->acq[i], NULL);
    if (c->surf) vkDestroySurfaceKHR(V.inst, c->surf, NULL);
    free(c);
}
