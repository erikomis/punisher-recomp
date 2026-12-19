/*
 * Windows link stubs for the toolkit's D3D8 HLE layer.
 *
 * game/CMakeLists.txt builds the toolkit with XBOXRECOMP_BUILD_D3D8=OFF and
 * renders through NV2A + Vulkan (the same path as Android). Two toolkit
 * libraries still carry Windows-only references to the D3D8 HLE:
 *
 *   src/video/video_pump.c, video_player.c  -- Media Foundation FMV player
 *                                              (only used for .wmv files)
 *   src/nv2a/nv2a_pgraph_d3d11.c            -- D3D11 PGRAPH translator
 *
 * Providing these stubs keeps those objects linkable without pulling in the
 * D3D11/OpenGL D3D8 device. The Punisher's movies are Bink (.bik) and
 * decoded by the title itself, and its graphics go through the Vulkan
 * back end, so neither path is reached at run time.
 */
#include "d3d/d3d8_xbox.h"

IDirect3D8 *xbox_Direct3DCreate8(UINT SDKVersion)
{
    (void)SDKVersion;
    return NULL;
}

IDirect3DDevice8 *xbox_GetD3DDevice(void)
{
    return NULL;
}

IDirect3DDevice8 *d3d8_GetDevice(void)
{
    return NULL;
}

UINT d3d8_GetBackbufferWidth(void)
{
    return 0;
}

UINT d3d8_GetBackbufferHeight(void)
{
    return 0;
}

HRESULT d3d8_CreateTextureImpl(UINT Width, UINT Height, UINT Levels,
                               DWORD Usage, D3DFORMAT Format,
                               IDirect3DTexture8 **ppTex)
{
    (void)Width;
    (void)Height;
    (void)Levels;
    (void)Usage;
    (void)Format;
    if (ppTex)
        *ppTex = NULL;
    return E_FAIL;
}
