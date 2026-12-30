#ifndef VK_D3D_H
#define VK_D3D_H

/* Vulkan unter dem Hardware-Renderer.
 *
 * hw_d3d11.c, hw_present.c und hw_upscale.c zeichnen ueber die Schnittstelle
 * von D3D11. vk_d3d.c stellt genau den Teil davon, den sie benutzen, noch
 * einmal bereit und fuehrt ihn mit Vulkan aus. Der ganze Renderer (Caches,
 * Ruecklesen, Schichten, Texturfilter) ist dadurch fuer beide derselbe Code;
 * ausgetauscht wird nur Device und Context. docs/VULKAN.md. */
#include <stdint.h>
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

/* Device und Context wie D3D11CreateDevice; 0 = kein brauchbares Vulkan.
 * cache_dir: Ordner fuer den Pipeline-Cache (NULL = keiner). */
int vkd_create(ID3D11Device **dev, ID3D11DeviceContext **ctx, const char *cache_dir);
/* 1, solange ein Vulkan-Device besteht. */
int vkd_active(void);
const char *vkd_name(void);             /* Grafikkarte */
unsigned long long vkd_vram(void);      /* Bytes */

/* Signatur von D3DCompile: sucht den fertig uebersetzten Shader (vk_spirv.h)
 * zu Quelltext, Makros und Einsprung. */
HRESULT WINAPI vkd_compile(LPCVOID src, SIZE_T len, LPCSTR name, const D3D_SHADER_MACRO *defs,
                           ID3DInclude *inc, LPCSTR entry, LPCSTR target, UINT f1, UINT f2,
                           ID3DBlob **code, ID3DBlob **err);
/* Zugeschnittener Pixelshader: w = Zustand (47 Woerter, spec_key). */
HRESULT vkd_create_spec(ID3D11Device *dev, const uint32_t w[47], int filt, int fixz,
                        ID3D11PixelShader **ps);
/* Liegt die Pipeline zum jetzigen Zustand von ctx bereit? Wenn nicht, wird sie
 * nebenher gebaut (sync: sofort). So haelt das Uebersetzen das Spiel nicht an. */
int vkd_ready(ID3D11DeviceContext *ctx, int sync);

/* Fensterausgabe (statt DXGI). begin liefert das naechste Bild als Ziel
 * (NULL: gerade keins frei, *again = 1: gleich noch einmal versuchen);
 * present zeigt es. */
typedef struct VkdChain VkdChain;
VkdChain *vkd_chain_create(void *hwnd);
ID3D11RenderTargetView *vkd_chain_begin(VkdChain *c, int w, int h, int *again);
int vkd_chain_present(VkdChain *c);
void vkd_chain_destroy(VkdChain *c);
int vkd_chain_dead(const VkdChain *c);     /* Fensterflaeche verloren, Kette neu anlegen */
int vkd_lost(void);                         /* Grafikkarte weg, es kommt kein Bild mehr */

#endif
