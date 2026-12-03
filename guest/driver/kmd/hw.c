/*
 * SVGA II device access: index/value registers, the command FIFO and the
 * screen object used for scan-out.
 *
 * Protocol facts come from svga_reg.h (Mesa, MIT) and our own vmvga device
 * code. SPDX-License-Identifier: MIT
 */
#include "svgakmd.h"

/* ------------------------------------------------------------------ */
/* Registers                                                           */
/* ------------------------------------------------------------------ */

/* The SVGA II I/O BAR: a 32-bit index port at +0 and a value port at +1. */
ULONG svk_reg_read(SVK_ADAPTER *a, ULONG index)
{
    KIRQL irql;
    ULONG v;
    irql = svk_lock(&a->RegLock);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_INDEX_PORT), index);
    v = READ_PORT_ULONG((PULONG)(a->IoBase + SVGA_VALUE_PORT));
    svk_unlock(&a->RegLock, irql);
    return v;
}

void svk_reg_write(SVK_ADAPTER *a, ULONG index, ULONG value)
{
    KIRQL irql;
    irql = svk_lock(&a->RegLock);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_INDEX_PORT), index);
    WRITE_PORT_ULONG((PULONG)(a->IoBase + SVGA_VALUE_PORT), value);
    svk_unlock(&a->RegLock, irql);
}

/* ------------------------------------------------------------------ */
/* FIFO                                                                */
/* ------------------------------------------------------------------ */

/*
 * Ask the device to process the FIFO and wait until it is idle
 * (svga_reg.h, "FIFO Synchronization Registers": write SYNC, poll BUSY).
 */
void svk_fifo_sync(SVK_ADAPTER *a)
{
    ULONG spins = 0;
    svk_reg_write(a, SVGA_REG_SYNC, 1);
    while (svk_reg_read(a, SVGA_REG_BUSY) != 0) {
        if (++spins > 1000000) {
            SVK_LOG("fifo_sync: device stays busy, giving up\n");
            break;
        }
    }
}

static ULONG fifo_free_bytes(SVK_ADAPTER *a)
{
    ULONG min = a->Fifo[SVGA_FIFO_MIN];
    ULONG max = a->Fifo[SVGA_FIFO_MAX];
    ULONG next = a->Fifo[SVGA_FIFO_NEXT_CMD];
    ULONG stop = a->Fifo[SVGA_FIFO_STOP];
    /* One word stays empty so that NEXT_CMD == STOP always means "empty". */
    if (next >= stop)
        return (max - next) + (stop - min) - 4;
    return stop - next - 4;
}

/*
 * Append one complete command (`count` 32-bit words) to the FIFO. Words are
 * written one at a time and may wrap from MAX back to MIN; NEXT_CMD only
 * moves once the whole command is in, so the device never sees half of it.
 */
void svk_fifo_write_cmd(SVK_ADAPTER *a, const ULONG *words, ULONG count)
{
    KIRQL irql;
    ULONG i, next, min, max;

    if (a->Fifo == NULL)
        return;
    if (count * 4 + 4 > a->FifoSize / 2) {
        SVK_LOG("fifo: command of %u words too large\n", count);
        return;
    }

    irql = svk_lock(&a->FifoLock);
    while (fifo_free_bytes(a) < count * 4)
        svk_fifo_sync(a);

    min = a->Fifo[SVGA_FIFO_MIN];
    max = a->Fifo[SVGA_FIFO_MAX];
    next = a->Fifo[SVGA_FIFO_NEXT_CMD];
    for (i = 0; i < count; i++) {
        a->Fifo[next / 4] = words[i];
        next += 4;
        if (next >= max)
            next = min;
    }
    KeMemoryBarrier();
    a->Fifo[SVGA_FIFO_NEXT_CMD] = next;
    KeMemoryBarrier();
    svk_unlock(&a->FifoLock, irql);

    /* Kick the device so it processes the FIFO now (we don't wait here). */
    svk_reg_write(a, SVGA_REG_SYNC, 1);
}

/* ------------------------------------------------------------------ */
/* Screen                                                              */
/* ------------------------------------------------------------------ */

/*
 * Tell the host which part of the screen changed. With screen objects this
 * is a blit from the "GMR framebuffer" (our primary, in VRAM) to screen 0,
 * the screen-object present path; vmvga also needs a full-screen one after
 * each DEFINE_SCREEN before it shows the new backing. Without screen
 * objects: the legacy SVGA_CMD_UPDATE.
 */
void svk_update_rect(SVK_ADAPTER *a, LONG x, LONG y, LONG w, LONG h)
{
    if (w <= 0 || h <= 0)
        return;
    if (a->ScreenObjects && a->ScreenDefined) {
        ULONG cmd[8];
        cmd[0] = SVGA_CMD_BLIT_GMRFB_TO_SCREEN;
        cmd[1] = (ULONG)x;          /* srcOrigin */
        cmd[2] = (ULONG)y;
        cmd[3] = (ULONG)x;          /* destRect left, top, right, bottom */
        cmd[4] = (ULONG)y;
        cmd[5] = (ULONG)(x + w);
        cmd[6] = (ULONG)(y + h);
        cmd[7] = 0;                 /* screen id */
        svk_fifo_write_cmd(a, cmd, 8);
    } else {
        ULONG cmd[5];
        cmd[0] = SVGA_CMD_UPDATE;
        cmd[1] = (ULONG)x;
        cmd[2] = (ULONG)y;
        cmd[3] = (ULONG)w;
        cmd[4] = (ULONG)h;
        svk_fifo_write_cmd(a, cmd, 5);
    }
}

/* The source of BLIT_GMRFB_TO_SCREEN: the primary in VRAM, 32 bpp. */
static void define_gmrfb(SVK_ADAPTER *a, ULONGLONG vramOffset, ULONG pitch)
{
    ULONG cmd[5];
    cmd[0] = SVGA_CMD_DEFINE_GMRFB;
    cmd[1] = SVGA_GMR_FRAMEBUFFER;   /* ptr.gmrId */
    cmd[2] = (ULONG)vramOffset;      /* ptr.offset */
    cmd[3] = pitch;                  /* bytesPerLine */
    cmd[4] = 32 | (24 << 8);         /* format: bitsPerPixel 32, colorDepth 24 */
    svk_fifo_write_cmd(a, cmd, 5);
}

/*
 * Show `width` x `height` (32 bpp) from VRAM offset `vramOffset` with the
 * given pitch. With screen objects this is SVGA_CMD_DEFINE_SCREEN for
 * screen 0 backed by the framebuffer GMR (VRAM); otherwise the legacy
 * WIDTH/HEIGHT registers, where the device decides the offset itself.
 */
NTSTATUS svk_set_scanout(SVK_ADAPTER *a, ULONG width, ULONG height,
                         ULONG pitch, ULONGLONG vramOffset)
{
    if (a->ScreenObjects) {
        struct {
            ULONG Cmd;
            SVGAFifoCmdDefineScreen Body;
        } c;
        RtlZeroMemory(&c, sizeof(c));
        c.Cmd = SVGA_CMD_DEFINE_SCREEN;
        c.Body.screen.structSize = sizeof(SVGAScreenObject);
        c.Body.screen.id = 0;
        c.Body.screen.flags = SVGA_SCREEN_MUST_BE_SET | SVGA_SCREEN_IS_PRIMARY;
        c.Body.screen.size.width = width;
        c.Body.screen.size.height = height;
        c.Body.screen.root.x = 0;
        c.Body.screen.root.y = 0;
        c.Body.screen.backingStore.ptr.gmrId = SVGA_GMR_FRAMEBUFFER;
        c.Body.screen.backingStore.ptr.offset = (ULONG)vramOffset;
        c.Body.screen.backingStore.pitch = pitch;
        c.Body.screen.cloneCount = 0;
        /* Legacy registers too, so the device leaves VGA mode. */
        svk_reg_write(a, SVGA_REG_ENABLE, SVGA_REG_ENABLE_ENABLE);
        svk_fifo_write_cmd(a, (const ULONG *)&c, sizeof(c) / 4);
        define_gmrfb(a, vramOffset, pitch);
        svk_fifo_sync(a);
        a->ScreenDefined = TRUE;
        SVK_LOG("scanout: screen object %ux%u pitch %u vram+0x%llx\n",
                width, height, pitch, vramOffset);
    } else {
        ULONG devPitch, fbOffset;
        svk_reg_write(a, SVGA_REG_WIDTH, width);
        svk_reg_write(a, SVGA_REG_HEIGHT, height);
        svk_reg_write(a, SVGA_REG_BITS_PER_PIXEL, 32);
        svk_reg_write(a, SVGA_REG_ENABLE, SVGA_REG_ENABLE_ENABLE);
        devPitch = svk_reg_read(a, SVGA_REG_BYTES_PER_LINE);
        fbOffset = svk_reg_read(a, SVGA_REG_FB_OFFSET);
        SVK_LOG("scanout: legacy %ux%u, device pitch %u fb+0x%x (want pitch %u vram+0x%llx)\n",
                width, height, devPitch, fbOffset, pitch, vramOffset);
        if (devPitch != pitch || fbOffset != vramOffset)
            return STATUS_NOT_SUPPORTED;
    }
    a->CurWidth = width;
    a->CurHeight = height;
    a->CurPitch = pitch;
    svk_update_rect(a, 0, 0, (LONG)width, (LONG)height);
    return STATUS_SUCCESS;
}

void svk_screen_blank(SVK_ADAPTER *a, BOOLEAN blank)
{
    /*
     * Milestone 1: vmvga accepts SVGA_SCREEN_BLANKING but keeps showing the
     * last picture, so blanking is only logged. Unblanking redraws.
     */
    SVK_LOG("screen %s\n", blank ? "blank" : "unblank");
    if (!blank && a->ScreenDefined)
        svk_update_rect(a, 0, 0, (LONG)a->CurWidth, (LONG)a->CurHeight);
}

/* Hand the display back to VGA (reset, bugcheck, driver stop). */
void svk_vga_mode(SVK_ADAPTER *a)
{
    if (a->IoBase == 0)
        return;
    if (a->ScreenDefined && a->Fifo) {
        ULONG cmd[2] = { SVGA_CMD_DESTROY_SCREEN, 0 };
        svk_fifo_write_cmd(a, cmd, 2);
        svk_fifo_sync(a);
    }
    a->ScreenDefined = FALSE;
    svk_reg_write(a, SVGA_REG_ENABLE, SVGA_REG_ENABLE_DISABLE);
}

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

NTSTATUS svk_hw_init(SVK_ADAPTER *a)
{
    ULONG id, min, memRegs;

    KeInitializeSpinLock(&a->RegLock);
    KeInitializeSpinLock(&a->FifoLock);

    /* Version negotiation: write the newest ID we speak, read back. */
    svk_reg_write(a, SVGA_REG_ID, SVGA_ID_2);
    id = svk_reg_read(a, SVGA_REG_ID);
    if (id != SVGA_ID_2) {
        SVK_LOG("device does not speak SVGA_ID_2 (got 0x%x)\n", id);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    a->SvgaId = id;
    a->Caps = svk_reg_read(a, SVGA_REG_CAPABILITIES);
    a->Caps2 = (a->Caps & SVGA_CAP_CAP2_REGISTER) ? svk_reg_read(a, SVGA_REG_CAP2) : 0;
    a->VramSize = svk_reg_read(a, SVGA_REG_VRAM_SIZE);
    a->FbSize = svk_reg_read(a, SVGA_REG_FB_SIZE);
    a->FifoSize = svk_reg_read(a, SVGA_REG_MEM_SIZE);
    a->MaxWidth = svk_reg_read(a, SVGA_REG_MAX_WIDTH);
    a->MaxHeight = svk_reg_read(a, SVGA_REG_MAX_HEIGHT);
    SVK_LOG("svga: caps 0x%08x caps2 0x%08x vram %u fb %u fifo %u max %ux%u\n",
            a->Caps, a->Caps2, a->VramSize, a->FbSize, a->FifoSize,
            a->MaxWidth, a->MaxHeight);

    if (a->VramSize > a->VramBarSize)
        a->VramSize = a->VramBarSize;
    if (a->FifoSize > a->FifoBarSize || a->FifoSize == 0)
        a->FifoSize = a->FifoBarSize;

    /* Map the FIFO (uncached: the device polls it) and VRAM. */
    a->Fifo = (volatile ULONG *)MmMapIoSpace(a->FifoPhys, a->FifoSize, MmNonCached);
    if (a->Fifo == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    /*
     * VRAM is plain guest RAM on QEMU, and KVM maps it write-back whatever
     * the guest asks for, so a cached CPU view is coherent with the device.
     * (On real hardware this would have to match the memory manager's
     * mapping of the segment.)
     */
    a->Vram = (PUCHAR)MmMapIoSpace(a->VramPhys, a->VramSize, MmCached);
    if (a->Vram == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /* FIFO layout: registers first, commands between MIN and MAX. */
    min = SVGA_FIFO_NUM_REGS * 4;
    if (a->Caps & SVGA_CAP_EXTENDED_FIFO) {
        memRegs = svk_reg_read(a, SVGA_REG_MEM_REGS);
        if (memRegs * 4 > min)
            min = memRegs * 4;
        if (min < PAGE_SIZE)
            min = PAGE_SIZE;
    } else {
        min = 4 * 4;
    }
    a->Fifo[SVGA_FIFO_MIN] = min;
    a->Fifo[SVGA_FIFO_MAX] = a->FifoSize;
    a->Fifo[SVGA_FIFO_NEXT_CMD] = min;
    a->Fifo[SVGA_FIFO_STOP] = min;
    KeMemoryBarrier();
    svk_reg_write(a, SVGA_REG_CONFIG_DONE, 1);

    a->FifoCaps = (a->Caps & SVGA_CAP_EXTENDED_FIFO) ? a->Fifo[SVGA_FIFO_CAPABILITIES] : 0;
    a->ScreenObjects = (a->FifoCaps & (SVGA_FIFO_CAP_SCREEN_OBJECT |
                                       SVGA_FIFO_CAP_SCREEN_OBJECT_2)) != 0;
    SVK_LOG("svga: fifo min 0x%x max 0x%x caps 0x%08x screen objects %u\n",
            min, a->FifoSize, a->FifoCaps, a->ScreenObjects);

    /* Interrupts stay masked in milestone 1 (fences complete synchronously). */
    if (a->Caps & SVGA_CAP_IRQMASK)
        svk_reg_write(a, SVGA_REG_IRQMASK, 0);
    return STATUS_SUCCESS;
}

void svk_hw_shutdown(SVK_ADAPTER *a)
{
    svk_vga_mode(a);
    if (a->IoBase)
        svk_reg_write(a, SVGA_REG_CONFIG_DONE, 0);
    if (a->Fifo) {
        MmUnmapIoSpace((PVOID)a->Fifo, a->FifoSize);
        a->Fifo = NULL;
    }
    if (a->Vram) {
        MmUnmapIoSpace(a->Vram, a->VramSize);
        a->Vram = NULL;
    }
}
