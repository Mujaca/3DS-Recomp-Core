/* hw_upscale.c auf WARP: liest w h fmt world opacity und RGBA von in.raw, schreibt
 * das vierfache Bild (Stufe 0) nach out.raw. */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/gpu/hw_upscale.h"

int main(int argc, char **argv)
{
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ID3D11ShaderResourceView *srv = NULL;
    ID3D11Resource *res;
    ID3D11Texture2D *st;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    HwuKey k = { 1, 0, 0, 0, 0, 0, 0, 0 };
    unsigned char *px;
    int hd[5], want, i;
    unsigned y;
    FILE *f;
    if (argc < 3 || (f = fopen(argv[1], "rb")) == NULL) return 2;
    if (fread(hd, 4, 5, f) != 5) return 2;
    k.w = (uint32_t)hd[0]; k.h = (uint32_t)hd[1]; k.fmt = (uint32_t)hd[2]; k.world = hd[3]; k.opacity = hd[4];
    px = (unsigned char *)malloc(k.w * k.h * 4u);
    if (fread(px, 4, k.w * k.h, f) != k.w * k.h) return 2;
    fclose(f);
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION,
                                 &dev, NULL, &ctx))) return 3;
    if (!hwu_init(dev, ctx, (void *)D3DCompile))
        return 4;
    hwu_find(&k, &want);
    if (!want) return 5;
    hwu_add(&k, px);
    for (i = 0; i < 6000 && srv == NULL; i++) {
        hwu_step(128 * 128);
        srv = (ID3D11ShaderResourceView *)hwu_find(&k, &want);
        if (!srv) Sleep(10);
    }
    if (!srv) return 6;
    ID3D11ShaderResourceView_GetResource(srv, &res);
    ID3D11Texture2D_GetDesc((ID3D11Texture2D *)res, &td);
    td.MipLevels = 1; td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0;
    td.MiscFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &st))) return 7;
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)st, 0, 0, 0, 0, res, 0, NULL);
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) return 8;
    f = fopen(argv[2], "wb");
    for (y = 0; y < td.Height; y++) fwrite((char *)m.pData + y * m.RowPitch, 4, td.Width, f);
    fclose(f);
    hwu_release();
    return 0;
}
