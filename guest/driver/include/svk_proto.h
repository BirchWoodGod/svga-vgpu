/*
 * svga-vgpu: the private protocol between our user-mode driver (svgaum.dll)
 * and kernel-mode driver (svgavgpu.sys). SPDX-License-Identifier: MIT
 *
 * 1. Allocation private data (SVK_ALLOC_INFO) describes every allocation.
 * 2. The UMD's command buffer is a stream of SVGA3D commands (id, size,
 *    body) for the device's DX path, plus a few private commands with ids
 *    SVK_UCMD_* that the KMD handles itself. Surface ids are unknown to the
 *    UMD: it writes 0 and adds a patch location (AllocationIndex,
 *    PatchOffset); the KMD's DxgkDdiRender writes the allocation's sid there.
 */
#pragma once

#define SVK_ALLOC_MAGIC 0x53564b41 /* 'SVKA' */

typedef enum _SVK_ALLOC_TYPE {
    SVK_ALLOC_PRIMARY = 1, /* D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE */
    SVK_ALLOC_SHADOW  = 2, /* D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE */
    SVK_ALLOC_STAGING = 3, /* D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE */
    SVK_ALLOC_GENERIC = 4, /* a D3D resource from the UMD: a guest-backed surface */
    SVK_ALLOC_GDI     = 5, /* D3DKMDT_STANDARDALLOCATION_GDISURFACE other than TEXTURE: linear, CPU engine only */
} SVK_ALLOC_TYPE;

typedef struct _SVK_ALLOC_INFO {
    unsigned int Magic;          /* SVK_ALLOC_MAGIC */
    unsigned int Type;           /* SVK_ALLOC_TYPE */
    unsigned int Width;
    unsigned int Height;
    unsigned int Pitch;          /* bytes per line (mip 0) */
    unsigned int Bpp;            /* bits per pixel */
    int Format;                  /* D3DDDIFORMAT for standard allocations */
    unsigned int SourceId;
    unsigned int RefreshNum, RefreshDen;
    unsigned int Size;           /* bytes */
    /* GENERIC (guest-backed surface) */
    unsigned int SvgaFormat;     /* SVGA3dSurfaceFormat */
    unsigned int Depth;
    unsigned int MipLevels;
    unsigned int ArraySize;
    unsigned int SampleCount;
    unsigned long long SurfaceFlags; /* SVGA3dSurfaceAllFlags (bind flags...) */
    unsigned int Rgba;           /* pixel layout for blits: 1 = R8G8B8A8 (swap with BGRA) */
    unsigned int Flags;          /* SVK_ALLOC_F_* */
} SVK_ALLOC_INFO;

#define SVK_ALLOC_F_SHARED  0x1  /* a shared resource (D3D10_DDI_RESOURCE_MISC_SHARED) */
#define SVK_ALLOC_F_NOCPU   0x2  /* not CpuVisible (shared resources: Windows 11 wants that) */
/*
 * A GDI surface (GENERIC for D3DKMDT_GDISURFACE_TEXTURE: a window's redirection
 * surface that DWM samples and DXGI presents into): GDI operations run on the
 * CPU engine against its VRAM, the device's copy is refreshed after them and
 * read back before them when the device wrote it (kmd/gdi.c).
 */
#define SVK_ALLOC_F_GDI     0x4

/* Escape: UMD log line {UINT magic; char text[]} -> KMD debug port */
#define SVK_ESCAPE_LOG  0x53564c47 /* 'SVLG' */

/* private commands in the UMD stream (SVGA3dCmdHeader id) */
#define SVK_UCMD_BASE   0x53560100
#define SVK_UCMD_SHADER (SVK_UCMD_BASE + 1)   /* SVK_UCMD_SHADER_BODY + code */
/*
 * A flip (DXGI Present with Flags.Flip, Windows 8+ DWM): one 32-bit surface id,
 * patched like any other sid, of the allocation the stream has just read back.
 * The KMD shows that allocation once the buffer has run.
 */
#define SVK_UCMD_FLIP   (SVK_UCMD_BASE + 2)

typedef struct _SVK_UCMD_SHADER_BODY {
    unsigned int ShaderId;       /* DX shader id (cotable index) */
    unsigned int Type;           /* SVGA3dShaderType */
    unsigned int Bytes;          /* size of the token stream that follows */
} SVK_UCMD_SHADER_BODY;
