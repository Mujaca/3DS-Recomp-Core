/* Nur Typen: uebersetzt wird ausserhalb von Windows nie (vk_spirv.h). */
#ifndef POSIX_D3DCOMPILER_H
#define POSIX_D3DCOMPILER_H
#include <d3dcommon.h>
#define D3DCOMPILE_DEBUG 0x1u
#define D3DCOMPILE_SKIP_OPTIMIZATION 0x4u
#define D3DCOMPILE_ENABLE_STRICTNESS 0x800u
#define D3DCOMPILE_IEEE_STRICTNESS 0x2000u
#define D3DCOMPILE_OPTIMIZATION_LEVEL0 0x4000u
#define D3DCOMPILE_OPTIMIZATION_LEVEL1 0u
#define D3DCOMPILE_OPTIMIZATION_LEVEL2 0xC000u
#define D3DCOMPILE_OPTIMIZATION_LEVEL3 0x8000u
#define D3DCOMPILE_WARNINGS_ARE_ERRORS 0x40000u
typedef HRESULT (*pD3DCompile)(const void *data, SIZE_T size, const char *name, const D3D_SHADER_MACRO *defs,
                               ID3DInclude *inc, const char *entry, const char *target, UINT flags,
                               UINT eflags, ID3DBlob **code, ID3DBlob **errors);
#endif
