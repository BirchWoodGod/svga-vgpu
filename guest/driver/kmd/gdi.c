/*
 * GDI hardware acceleration (DxgkDdiRenderKm) on the CPU engine, Windows 8+.
 *
 * Why: with GDI surfaces refused, Windows 8+ gives every window a redirection
 * bitmap in system memory, presents a windowed D3D blt-model swap chain into
 * a CPU staging surface and lets DWM upload the picture now and then (DWM
 * composed a 100 fps window ~8 times a second, docs/own-driver.md finding 56).
 * With D3DKMDT_GDISURFACE_TEXTURE supported, the redirection surface is a
 * texture DWM samples and DXGI presents into on the device.
 *
 * GDI surfaces live in VRAM. A TEXTURE is also a guest-backed surface over
 * that VRAM (SVK_ALLOC_GENERIC + SVK_ALLOC_F_GDI) for DWM and DXGI; the other
 * types (staging, lookup table) are plain linear VRAM (SVK_ALLOC_GDI). The
 * operations CDD sends (bit blt with ROPs, color fill, alpha blend, stretch
 * blt, transparent blt, ClearType blend) run here on the CPU at submission,
 * following the per-pixel rules in Microsoft's DXGK_GDIARG_* documentation;
 * dx.c keeps the device's copy of a TEXTURE in step (svk_gdi_cpu_begin/end).
 *
 * SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"

/* ------------------------------------------------------------------ */
/* RenderKm: commands -> DMA buffer                                    */
/* ------------------------------------------------------------------ */

static void gdi_ref(SVK_SURF_REF *s, const DXGKARG_RENDER *pArg, UINT index)
{
    const DXGK_ALLOCATIONLIST *al;
    const SVK_ALLOCATION *alloc;
    RtlZeroMemory(s, sizeof(*s));
    s->AllocIndex = index;
    if (index >= pArg->AllocationListSize)
        return;
    al = &pArg->pAllocationList[index];
    alloc = al->hDeviceSpecificAllocation;
    if (al->SegmentId != 0)
        s->Address = (ULONGLONG)al->PhysicalAddress.QuadPart;
    if (alloc && alloc->Info.Magic == SVK_ALLOC_MAGIC) {
        s->Pitch = alloc->Info.Pitch;
        s->Bpp = alloc->Info.Bpp;
        s->Width = alloc->Info.Width;
        s->Height = alloc->Info.Height;
        s->Alloc = (SVK_ALLOCATION *)alloc;
    }
}

NTSTATUS svk_gdi_render(SVK_ADAPTER *a, DXGKARG_RENDER *pArg)
{
    const UCHAR *p = pArg->pCommand, *end = p + pArg->CommandLength;
    UCHAR *dma = pArg->pDmaBuffer, *dmaEnd = dma + pArg->DmaSize;
    D3DDDI_PATCHLOCATIONLIST *pl = pArg->pPatchLocationListOut;
    UINT plLeft = pArg->PatchLocationListOutSize;
    UNREFERENCED_PARAMETER(a);

    while (p + FIELD_OFFSET(DXGK_RENDERKM_COMMAND, Command) <= end) {
        const DXGK_RENDERKM_COMMAND *k = (const DXGK_RENDERKM_COMMAND *)p;
        SVK_CMD_GDI *c = (SVK_CMD_GDI *)dma;
        const RECT *rects = NULL;
        UINT nrects = 0, idx[SVK_GDI_REFS], i, nref = 0;
        ULONG size;

        if (k->CommandSize == 0 || p + k->CommandSize > end)
            break;
        for (i = 0; i < SVK_GDI_REFS; i++)
            idx[i] = (UINT)-1;
        switch (k->OpCode) {
        case DXGK_GDIOP_BITBLT:
            idx[0] = k->Command.BitBlt.DstAllocationIndex;
            idx[1] = k->Command.BitBlt.SrcAllocationIndex;
            nrects = k->Command.BitBlt.NumSubRects;
            rects = k->Command.BitBlt.pSubRects;
            break;
        case DXGK_GDIOP_COLORFILL:
            idx[0] = k->Command.ColorFill.DstAllocationIndex;
            nrects = k->Command.ColorFill.NumSubRects;
            rects = k->Command.ColorFill.pSubRects;
            break;
        case DXGK_GDIOP_ALPHABLEND:
            idx[0] = k->Command.AlphaBlend.DstAllocationIndex;
            idx[1] = k->Command.AlphaBlend.SrcAllocationIndex;
            nrects = k->Command.AlphaBlend.NumSubRects;
            rects = k->Command.AlphaBlend.pSubRects;
            break;
        case DXGK_GDIOP_STRETCHBLT:
            idx[0] = k->Command.StretchBlt.DstAllocationIndex;
            idx[1] = k->Command.StretchBlt.SrcAllocationIndex;
            nrects = k->Command.StretchBlt.NumSubRects;
            rects = k->Command.StretchBlt.pSubRects;
            break;
        case DXGK_GDIOP_TRANSPARENTBLT:
            idx[0] = k->Command.TransparentBlt.DstAllocationIndex;
            idx[1] = k->Command.TransparentBlt.SrcAllocationIndex;
            nrects = k->Command.TransparentBlt.NumSubRects;
            rects = k->Command.TransparentBlt.pSubRects;
            break;
        case DXGK_GDIOP_CLEARTYPEBLEND:
            idx[0] = k->Command.ClearTypeBlend.DstAllocationIndex;
            idx[2] = k->Command.ClearTypeBlend.AlphaSurfAllocationIndex;
            if (k->Command.ClearTypeBlend.Gamma != D3DKM_INVALID_GAMMA_INDEX)
                idx[3] = k->Command.ClearTypeBlend.GammaSurfAllocationIndex;
            nrects = k->Command.ClearTypeBlend.NumSubRects;
            rects = k->Command.ClearTypeBlend.pSubRects;
            break;
        default:                 /* DXGK_GDIOP_ESCAPE: "driver ignores this command" */
            p += k->CommandSize;
            continue;
        }
        if (rects == NULL)
            nrects = 0;
        for (i = 0; i < SVK_GDI_REFS; i++)
            if (idx[i] != (UINT)-1)
                nref++;
        size = sizeof(*c) + nrects * sizeof(RECT);
        if (dma + size > dmaEnd || plLeft < nref) {
            if (dma == (UCHAR *)pArg->pDmaBuffer)
                return STATUS_INVALID_PARAMETER;    /* one command larger than a whole buffer */
            pArg->pCommand = p;                      /* the rest in the next buffer */
            pArg->pDmaBuffer = dma;
            pArg->pPatchLocationListOut = pl;
            return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        }
        RtlZeroMemory(c, sizeof(*c));
        c->Hdr.Op = SVK_OP_GDI;
        c->Hdr.Size = size;
        RtlCopyMemory(&c->Cmd, k, min(k->CommandSize, (UINT)sizeof(c->Cmd)));
        c->NumRects = nrects;
        if (nrects)
            RtlCopyMemory(c + 1, rects, nrects * sizeof(RECT));
        for (i = 0; i < SVK_GDI_REFS; i++) {
            if (idx[i] == (UINT)-1)
                continue;
            gdi_ref(&c->Ref[i], pArg, idx[i]);
            /* tell the memory manager the buffer uses it; Patch resolves by AllocIndex */
            RtlZeroMemory(pl, sizeof(*pl));
            pl->AllocationIndex = idx[i];
            pl->PatchOffset = (UINT)((UCHAR *)&c->Ref[i].Address - (UCHAR *)pArg->pDmaBuffer);
            pl++;
            plLeft--;
        }
        {
            static LONG n;
            if (InterlockedIncrement(&n) <= 40)
                SVK_LOG("RenderKm op %d: %u rect(s), dst %ux%u type %u\n", (int)k->OpCode, nrects,
                        c->Ref[0].Width, c->Ref[0].Height, c->Ref[0].Alloc ? c->Ref[0].Alloc->Info.Type : 0);
        }
        dma += size;
        p += k->CommandSize;
    }
    pArg->pCommand = p;
    pArg->pDmaBuffer = dma;
    pArg->pPatchLocationListOut = pl;
    return STATUS_SUCCESS;
}

void svk_gdi_resolve(SVK_CMD_GDI *c, const DXGK_ALLOCATIONLIST *list, UINT n)
{
    ULONG i;
    for (i = 0; i < SVK_GDI_REFS; i++) {
        SVK_SURF_REF *s = &c->Ref[i];
        if (s->Alloc == NULL && s->Pitch == 0)
            continue;
        if (s->AllocIndex < n && list[s->AllocIndex].SegmentId)
            s->Address = (ULONGLONG)list[s->AllocIndex].PhysicalAddress.QuadPart;
    }
}

/* ------------------------------------------------------------------ */
/* Execution on the CPU                                                */
/* ------------------------------------------------------------------ */

typedef struct _GDI_SURF {
    PUCHAR Base;                 /* VRAM pointer of pixel (0, 0) */
    ULONG Pitch, Width, Height, Bpp;
} GDI_SURF;

static BOOLEAN gdi_surf(SVK_ADAPTER *a, const SVK_SURF_REF *r, ULONG pitchOverride, GDI_SURF *s)
{
    ULONGLONG off, need;
    RtlZeroMemory(s, sizeof(*s));
    if (r->Address < (ULONGLONG)a->VramPhys.QuadPart || r->Alloc == NULL)
        return FALSE;
    s->Pitch = pitchOverride ? pitchOverride : r->Pitch;
    s->Width = r->Width;
    s->Height = r->Height;
    s->Bpp = r->Bpp ? r->Bpp : 32;
    off = r->Address - (ULONGLONG)a->VramPhys.QuadPart;
    need = (ULONGLONG)s->Pitch * s->Height;
    if (s->Pitch == 0 || off + need > a->VramSize)
        return FALSE;
    s->Base = a->Vram + off;
    return TRUE;
}

#define PX(s, x, y) ((PULONG)((s)->Base + (SIZE_T)(y) * (s)->Pitch) + (x))

static BOOLEAN clip(RECT *r, const GDI_SURF *s)
{
    if (r->left < 0) r->left = 0;
    if (r->top < 0) r->top = 0;
    if (r->right > (LONG)s->Width) r->right = (LONG)s->Width;
    if (r->bottom > (LONG)s->Height) r->bottom = (LONG)s->Height;
    return r->right > r->left && r->bottom > r->top;
}

/* GDI ROP3 on 32-bit values: bit i of rop = result for (P, S, D) = (i>>2, i>>1, i) & 1 */
static __inline ULONG rop3(UCHAR rop, ULONG P, ULONG S, ULONG D)
{
    ULONG r = 0, i;
    switch (rop) {
    case 0xCC: return S;         /* SRCCOPY */
    case 0xF0: return P;         /* PATCOPY */
    case 0x66: return S ^ D;     /* SRCINVERT */
    case 0x88: return S & D;     /* SRCAND */
    case 0xEE: return S | D;     /* SRCPAINT */
    case 0x5A: return P ^ D;     /* PATINVERT */
    case 0x55: return ~D;        /* DSTINVERT */
    case 0x00: return 0;         /* BLACKNESS */
    case 0xFF: return 0xFFFFFFFF; /* WHITENESS */
    case 0xAA: return D;
    }
    for (i = 0; i < 8; i++)
        if (rop & (1 << i))
            r |= ((i & 4) ? P : ~P) & ((i & 2) ? S : ~S) & ((i & 1) ? D : ~D);
    return r;
}

static UCHAR bitblt_rop(const DXGK_GDIARG_BITBLT *b)
{
    switch (b->Rop) {
    case DXGK_GDIROP_SRCINVERT: return 0x66;
    case DXGK_GDIROP_SRCAND: return 0x88;
    case DXGK_GDIROP_SRCOR: return 0xEE;
    case DXGK_GDIROP_ROP3: return (UCHAR)b->Rop3;
    default: return 0xCC;
    }
}

static UCHAR fill_rop(const DXGK_GDIARG_COLORFILL *f)
{
    switch (f->Rop) {
    case DXGK_GDIROPCF_PATINVERT: return 0x5A;
    case DXGK_GDIROPCF_PDXN: return 0xA5;      /* ~(P ^ D) */
    case DXGK_GDIROPCF_DSTINVERT: return 0x55;
    case DXGK_GDIROPCF_PATAND: return 0xA0;    /* P & D */
    case DXGK_GDIROPCF_PATOR: return 0xFA;     /* P | D */
    case DXGK_GDIROPCF_ROP3: return (UCHAR)f->Rop3;
    default: return 0xF0;                      /* PATCOPY */
    }
}

static __inline ULONG ch(ULONG v, int sh) { return (v >> sh) & 0xff; }

/* (a * b + 127) / 255 */
static __inline ULONG mul255(ULONG a, ULONG b)
{
    ULONG t = a * b + 128;
    return (t + (t >> 8)) >> 8;
}

/* GDI AlphaBlend: premultiplied source (AC_SRC_ALPHA) or constant alpha only */
static __inline ULONG alpha_px(ULONG s, ULONG d, ULONG sca, BOOLEAN srcAlpha)
{
    ULONG out = 0;
    int sh;
    if (srcAlpha) {
        ULONG sa = mul255(ch(s, 24), sca), inv = 255 - sa;
        for (sh = 0; sh < 32; sh += 8) {
            ULONG v = mul255(ch(s, sh), sca) + mul255(ch(d, sh), inv);
            out |= (v > 255 ? 255 : v) << sh;
        }
    } else {
        ULONG inv = 255 - sca;
        for (sh = 0; sh < 32; sh += 8)
            out |= (mul255(ch(s, sh), sca) + mul255(ch(d, sh), inv)) << sh;
    }
    return out;
}

/* ClearType blend, per Microsoft's DXGK_GDIARG_CLEARTYPEBLEND remarks */
static __inline ULONG cleartype_px(ULONG D, ULONG A, ULONG color, ULONG color2, const UCHAR *gamma,
                                   const UCHAR *invGamma)
{
    ULONG out = D & 0xff000000;
    int sh;
    for (sh = 0; sh < 24; sh += 8) {
        ULONG a = ch(A, sh), d = ch(D, sh), c = ch(color, sh), v;
        if (gamma) {
            if (a == 0)
                v = d;
            else if (a == 255)
                v = ch(color2, sh);
            else {
                LONG t = gamma[d];
                LONG x = t + (((LONG)c - t) * (LONG)a + (c >= (ULONG)t ? 127 : -127)) / 255;
                v = invGamma[x < 0 ? 0 : x > 255 ? 255 : x];
            }
        } else {
            /* invalid gamma index: A.r where the colour brightens, A.g where it darkens */
            ULONG aa = c >= d ? ch(A, 16) : ch(A, 8);
            LONG x = (LONG)d + (((LONG)c - (LONG)d) * (LONG)aa) / 255;
            v = (ULONG)(x < 0 ? 0 : x > 255 ? 255 : x);
        }
        out |= v << sh;
    }
    return out;
}

/* source coordinate for destination x/y of a (possibly stretched, mirrored) blt */
static __inline LONG map_coord(LONG d, LONG dlo, LONG dlen, LONG slo, LONG slen, BOOLEAN mirror)
{
    LONG o;
    if (dlen <= 0)
        return slo;
    o = (LONG)(((LONGLONG)(2 * (d - dlo) + 1) * slen) / (2LL * dlen));   /* pixel centres */
    if (o >= slen) o = slen - 1;
    if (o < 0) o = 0;
    return mirror ? slo + slen - 1 - o : slo + o;
}

static void run_rect(SVK_ADAPTER *a, const SVK_CMD_GDI *c, GDI_SURF *dst, GDI_SURF *src, GDI_SURF *alpha,
                     GDI_SURF *gam, RECT r)
{
    const DXGK_RENDERKM_COMMAND *k = &c->Cmd;
    LONG x, y;
    UNREFERENCED_PARAMETER(a);
    if (!clip(&r, dst))
        return;
    switch (k->OpCode) {
    case DXGK_GDIOP_COLORFILL: {
        UCHAR rop = fill_rop(&k->Command.ColorFill);
        ULONG col = k->Command.ColorFill.Color;
        for (y = r.top; y < r.bottom; y++) {
            PULONG d = PX(dst, 0, y);
            if (rop == 0xF0)
                for (x = r.left; x < r.right; x++) d[x] = col;
            else
                for (x = r.left; x < r.right; x++) d[x] = rop3(rop, col, 0, d[x]);
        }
        break;
    }
    case DXGK_GDIOP_BITBLT: {
        const DXGK_GDIARG_BITBLT *b = &k->Command.BitBlt;
        UCHAR rop = bitblt_rop(b);
        LONG dx = b->SrcRect.left - b->DstRect.left, dy = b->SrcRect.top - b->DstRect.top;
        LONG w = r.right - r.left, ystart, yend, ystep;
        if (src == NULL || r.left + dx < 0 || r.top + dy < 0 || r.right + dx > (LONG)src->Width ||
            r.bottom + dy > (LONG)src->Height)
            break;
        /* same surface, overlapping (scrolling): copy rows in the safe order */
        if (src->Base == dst->Base && dy > 0) {
            ystart = r.top; yend = r.bottom; ystep = 1;
        } else if (src->Base == dst->Base) {
            ystart = r.bottom - 1; yend = r.top - 1; ystep = -1;
        } else {
            ystart = r.top; yend = r.bottom; ystep = 1;
        }
        for (y = ystart; y != yend; y += ystep) {
            PULONG d = PX(dst, r.left, y), s = PX(src, r.left + dx, y + dy);
            if (src->Bpp == 8 && dst->Bpp == 8) {           /* lookup table init (A8) */
                RtlMoveMemory(dst->Base + (SIZE_T)y * dst->Pitch + r.left,
                              src->Base + (SIZE_T)(y + dy) * src->Pitch + r.left + dx, (SIZE_T)w);
            } else if (rop == 0xCC) {
                RtlMoveMemory(d, s, (SIZE_T)w * 4);
            } else {
                for (x = 0; x < w; x++) d[x] = rop3(rop, 0, s[x], d[x]);
            }
        }
        break;
    }
    case DXGK_GDIOP_ALPHABLEND: {
        const DXGK_GDIARG_ALPHABLEND *b = &k->Command.AlphaBlend;
        LONG dw = b->DstRect.right - b->DstRect.left, dh = b->DstRect.bottom - b->DstRect.top;
        LONG sw = b->SrcRect.right - b->SrcRect.left, sh = b->SrcRect.bottom - b->SrcRect.top;
        if (src == NULL || sw <= 0 || sh <= 0)
            break;
        for (y = r.top; y < r.bottom; y++) {
            LONG sy = map_coord(y, b->DstRect.top, dh, b->SrcRect.top, sh, FALSE);
            PULONG d = PX(dst, 0, y);
            if (sy < 0 || sy >= (LONG)src->Height)
                continue;
            for (x = r.left; x < r.right; x++) {
                LONG sx = map_coord(x, b->DstRect.left, dw, b->SrcRect.left, sw, FALSE);
                if (sx >= 0 && sx < (LONG)src->Width)
                    d[x] = alpha_px(*PX(src, sx, sy), d[x], b->SourceConstantAlpha, b->SourceHasAlpha);
            }
        }
        break;
    }
    case DXGK_GDIOP_STRETCHBLT:
    case DXGK_GDIOP_TRANSPARENTBLT: {
        BOOLEAN tb = k->OpCode == DXGK_GDIOP_TRANSPARENTBLT;
        const RECT *sr = tb ? &k->Command.TransparentBlt.SrcRect : &k->Command.StretchBlt.SrcRect;
        const RECT *dr = tb ? &k->Command.TransparentBlt.DstRect : &k->Command.StretchBlt.DstRect;
        BOOLEAN mx = !tb && k->Command.StretchBlt.MirrorX, my = !tb && k->Command.StretchBlt.MirrorY;
        ULONG key = tb ? (k->Command.TransparentBlt.Color & 0xffffff) : 0;
        LONG dw = dr->right - dr->left, dh = dr->bottom - dr->top;
        LONG sw = sr->right - sr->left, sh = sr->bottom - sr->top;
        if (src == NULL || sw <= 0 || sh <= 0)
            break;
        for (y = r.top; y < r.bottom; y++) {
            LONG sy = map_coord(y, dr->top, dh, sr->top, sh, my);
            PULONG d = PX(dst, 0, y);
            if (sy < 0 || sy >= (LONG)src->Height)
                continue;
            for (x = r.left; x < r.right; x++) {
                LONG sx = map_coord(x, dr->left, dw, sr->left, sw, mx);
                ULONG v;
                if (sx < 0 || sx >= (LONG)src->Width)
                    continue;
                v = *PX(src, sx, sy);
                if (!tb || (v & 0xffffff) != key)
                    d[x] = v;
            }
        }
        break;
    }
    case DXGK_GDIOP_CLEARTYPEBLEND: {
        const DXGK_GDIARG_CLEARTYPEBLEND *b = &k->Command.ClearTypeBlend;
        const UCHAR *g = NULL, *ig = NULL;
        if (alpha == NULL)
            break;
        if (b->Gamma != D3DKM_INVALID_GAMMA_INDEX) {
            if (gam == NULL || b->Gamma > 15)
                break;
            g = gam->Base + (SIZE_T)b->Gamma * gam->Pitch;
            ig = g + 256;
        }
        for (y = r.top; y < r.bottom; y++) {
            LONG ay = y + b->DstToAlphaOffsetY;
            PULONG d = PX(dst, 0, y);
            PULONG as;
            if (ay < 0 || ay >= (LONG)alpha->Height)
                continue;
            as = (PULONG)(alpha->Base + (SIZE_T)ay * alpha->Pitch);
            for (x = r.left; x < r.right; x++) {
                LONG ax = x + b->DstToAlphaOffsetX;
                if (ax < 0 || ax >= (LONG)alpha->Width)
                    continue;
                d[x] = cleartype_px(d[x], as[ax], b->Color, b->Color2, g, ig);
            }
        }
        break;
    }
    default:
        break;
    }
}

void svk_gdi_execute(SVK_ADAPTER *a, const SVK_CMD_GDI *c)
{
    const DXGK_RENDERKM_COMMAND *k = &c->Cmd;
    const RECT *rects = (const RECT *)(c + 1);
    GDI_SURF dst, src, alpha, gam;
    BOOLEAN haveSrc, haveAlpha, haveGam;
    ULONG srcPitch = 0, i;
    RECT bound;

    switch (k->OpCode) {
    case DXGK_GDIOP_BITBLT: srcPitch = k->Command.BitBlt.SrcPitch; bound = k->Command.BitBlt.DstRect; break;
    case DXGK_GDIOP_COLORFILL: bound = k->Command.ColorFill.DstRect; break;
    case DXGK_GDIOP_ALPHABLEND: srcPitch = k->Command.AlphaBlend.SrcPitch; bound = k->Command.AlphaBlend.DstRect; break;
    case DXGK_GDIOP_STRETCHBLT: srcPitch = k->Command.StretchBlt.SrcPitch; bound = k->Command.StretchBlt.DstRect; break;
    case DXGK_GDIOP_TRANSPARENTBLT:
        srcPitch = k->Command.TransparentBlt.SrcPitch;
        bound = k->Command.TransparentBlt.DstRect;
        break;
    case DXGK_GDIOP_CLEARTYPEBLEND: bound = k->Command.ClearTypeBlend.DstRect; break;
    default: return;
    }
    /* the device's copies of TEXTURE surfaces come back first, then the queue drains */
    for (i = 0; i < SVK_GDI_REFS; i++)
        svk_gdi_cpu_begin(a, c->Ref[i].Alloc, c->Ref[i].Address, NULL);
    svk_cb_drain(a);

    if (!gdi_surf(a, &c->Ref[0], k->OpCode == DXGK_GDIOP_BITBLT ? k->Command.BitBlt.DstPitch : 0, &dst)) {
        SVK_LOG_FEW(10, "gdi: op %d without a destination in VRAM (0x%llx)\n", (int)k->OpCode, c->Ref[0].Address);
        return;
    }
    haveSrc = gdi_surf(a, &c->Ref[1], srcPitch, &src);
    haveAlpha = gdi_surf(a, &c->Ref[2], k->OpCode == DXGK_GDIOP_CLEARTYPEBLEND ?
                         k->Command.ClearTypeBlend.AlphaSurfPitch : 0, &alpha);
    haveGam = gdi_surf(a, &c->Ref[3], 0, &gam);
    if (k->OpCode == DXGK_GDIOP_BITBLT && dst.Bpp == 8) {
        /* gamma lookup table (A8) filled from a staging surface: byte rows */
        dst.Width = dst.Pitch;
        if (haveSrc)
            src.Width = max(src.Width, src.Pitch);
    }
    if (c->NumRects == 0)
        run_rect(a, c, &dst, haveSrc ? &src : NULL, haveAlpha ? &alpha : NULL, haveGam ? &gam : NULL, bound);
    for (i = 0; i < c->NumRects; i++)
        run_rect(a, c, &dst, haveSrc ? &src : NULL, haveAlpha ? &alpha : NULL, haveGam ? &gam : NULL, rects[i]);

    svk_gdi_cpu_end(a, c->Ref[0].Alloc, c->Ref[0].Address, &bound);
    {
        static LONG n;
        if (InterlockedIncrement(&n) <= 30)
            SVK_LOG("gdi: op %d %d,%d-%d,%d %u rect(s) dst %ux%u pitch %u bpp %u type %u\n", (int)k->OpCode, bound.left,
                    bound.top, bound.right, bound.bottom, c->NumRects, dst.Width, dst.Height, dst.Pitch, dst.Bpp,
                    c->Ref[0].Alloc ? c->Ref[0].Alloc->Info.Type : 0);
    }
}
