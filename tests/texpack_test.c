/* texpack.c auf WARP: argv = Ordner, Sprache, Auftraege, Ausgabe.
 * Auftrag: fmt w h (int32) und w*h RGBA8. Ausgabe je Auftrag: Hash (uint64),
 * Breite und Hoehe des Bildes aus dem Paket (int32, 0 = keins), dann RGBA8. */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/gpu/texpack.h"

int main(int argc, char **argv)
{
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    FILE *in, *out;
    int hd[3], want;
    uint64_t key = 0;
    if (argc < 5 || (in = fopen(argv[3], "rb")) == NULL || (out = fopen(argv[4], "wb")) == NULL) return 2;
    printf("%d Bilder\n", texpack_init(argv[1], atoi(argv[2])));
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION,
                                 &dev, NULL, &ctx))) return 3;
    texpack_sync(1);
    while (fread(hd, 4, 3, in) == 3) {
        uint32_t f = (uint32_t)hd[0], w = (uint32_t)hd[1], h = (uint32_t)hd[2], y;
        unsigned char *px = (unsigned char *)malloc((size_t)w * h * 4u);
        ID3D11ShaderResourceView *srv;
        uint64_t hash;
        int size[2] = { 0, 0 };
        if (fread(px, 4, (size_t)w * h, in) != (size_t)w * h) return 4;
        hash = texpack_hash(px, f, w, h);
        fwrite(&hash, 8, 1, out);
        if (texpack_find(++key, f, w, h, &want) != NULL || !want) return 5;
        texpack_ask(key, f, w, h, px);
        texpack_step(dev, ctx, 0);
        srv = (ID3D11ShaderResourceView *)texpack_find(key, f, w, h, &want);
        if (want) return 6;
        if (srv) {
            ID3D11Resource *res;
            ID3D11Texture2D *st;
            D3D11_TEXTURE2D_DESC td;
            D3D11_MAPPED_SUBRESOURCE m;
            ID3D11ShaderResourceView_GetResource(srv, &res);
            ID3D11Texture2D_GetDesc((ID3D11Texture2D *)res, &td);
            td.MipLevels = 1; td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0;
            td.MiscFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &st))) return 7;
            ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)st, 0, 0, 0, 0, res, 0, NULL);
            if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) return 8;
            size[0] = (int)td.Width; size[1] = (int)td.Height;
            fwrite(size, 4, 2, out);
            for (y = 0; y < td.Height; y++) fwrite((char *)m.pData + y * m.RowPitch, 4, td.Width, out);
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
            ID3D11Texture2D_Release(st);
            ID3D11Resource_Release(res);
        } else fwrite(size, 4, 2, out);
        free(px);
    }
    fclose(out);
    texpack_release();
    return 0;
}
