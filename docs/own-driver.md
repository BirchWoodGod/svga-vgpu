# Our own Windows guest driver

Status: **design + milestone 1 started** (2026-12-02). Code: [`guest/driver/`](../guest/driver/).

Until now the guest has used VMware's own SVGA driver (WDDM 1.1 on Windows 7, 9.17
on Windows 11). Its current licence forbids using VMware Tools on any other
hypervisor (see [windows11.md](windows11.md)), so the project needs a driver of its
own: written from scratch, no VMware code, no VMware binaries in the guest at all.
It talks to the same virtual device, QEMU's vmvga (VMware SVGA II with our
patches), so the host side (vmvga → DXVK → Vulkan) stays as it is.

## Clean-room rules

Everything in `guest/driver/` is written for this project. Allowed sources:

- The SVGA II / SVGA3D protocol headers published with Mesa (MIT; Linux's copy is
  GPL-2.0 OR MIT). Vendored unchanged in `guest/driver/include/svga/` with a note.
- Mesa's `svga` gallium driver (MIT) and Linux `vmwgfx` (GPL/MIT) as a reference
  for how the protocol behaves. Read for facts, never copied.
- Microsoft's public WDK documentation and the documented DDIs/structures in the
  WDK headers. The headers and import libraries are used at build time only
  (fetched from Microsoft, never committed).
- Our own vmvga device code (what the device actually accepts).

Not allowed: VMware's Windows drivers or Tools (no downloads, no disassembly, no
"how does vm3dmp do it"), leaked Microsoft source, VirtualBox code (VirtualBox may be
read for protocol facts only, as in the win7extended rules).

## Architecture

```
 Windows guest                                       Linux host
┌───────────────────────────────────────────┐      ┌────────────────────────────┐
│ game / DWM                                │      │ QEMU vmvga (our patches)   │
│   │ D3D9 (later D3D10/11 via DXGI)        │      │  FIFO / command buffers    │
│ d3d9.dll runtime                          │      │  SVGA3D → D3D9/D3D11 calls │
│   │ D3D9 UMD DDI                          │      │      │                     │
│ svgaum.dll  (our UMD, milestone 2)        │      │  DXVK-native → Vulkan      │
│   │ SVGA3D command streams in DMA buffers │      └──────▲─────────────────────┘
│ dxgkrnl (WDDM scheduler + memory manager) │             │ SVGA II PCI device
│   │ DxgkDdi* calls                         │             │ (15AD:0405)
│ svgavgpu.sys (our KMD, milestone 1) ──────┼─────────────┘
└───────────────────────────────────────────┘ BAR0 ports, BAR1 VRAM, BAR2 FIFO
```

**Kernel-mode miniport (KMD), `svgavgpu.sys`.** A WDDM 1.1 display miniport
(`DXGKDDI_INTERFACE_VERSION_WIN7`), i.e. the full WDDM model with a GPU scheduler
and video memory manager, not a display-only driver (KMDOD needs WDDM 1.2 = Windows 8).
It owns the SVGA device: ID negotiation, FIFO, VRAM segment, modes and scan-out,
fences, and later GMRs/MOBs and SVGA3D context/surface ids.

**User-mode driver (UMD), `svgaum.dll` / `svgaum32.dll`** (milestone 2+). Implements
the D3D9 UMD DDI (`OpenAdapter`, `CreateDevice`, `CreateResource`, `DrawPrimitive`...),
translates it into SVGA3D commands (the VGPU9 command set vmvga already turns into D3D9
calls on DXVK), and hands them to the KMD as DMA buffers through the runtime's
`pfnRenderCb`. The KMD patches surface/GMR ids and submits them to the device. Later a
D3D10/11 UMD on the VGPU10 command set (vmvga already maps it to D3D11 on DXVK).
Our existing `guest/umd-shim` knowledge of the D3D9 DDI carries over.

**Why WDDM 1.1 first:** simplest model that still gives DWM/Aero and D3D9Ex on Windows 7,
and the same binary loads on Windows 10/11 (they still accept WDDM 1.x drivers: our
tests with VMware's 9.17 driver ran on Windows 11 as WDDM 1.1). WDDM 1.3/2.0 (needed for
D3D11 feature level 11 on Windows 10+, and for DX12 later) come after the D3D9 path
works.

## SVGA features used

| Feature | What for | When |
|---|---|---|
| Index/value ports (BAR0), `SVGA_ID_2` | registers, caps, VRAM/FIFO sizes | M1 |
| FIFO (BAR2) with `SVGA_CMD_UPDATE` | 2D: tell the host which rectangles changed | M1 |
| Screen object 0 (`SVGA_CMD_DEFINE_SCREEN`, backing in `SVGA_GMR_FRAMEBUFFER`) | scan-out of the WDDM primary straight from VRAM at any offset/pitch; mode change = redefine | M1 |
| `SVGA_REG_SYNC` / `SVGA_REG_BUSY` | wait for the FIFO (M1); replaced by fences + IRQ | M1 |
| `SVGA_CMD_FENCE` + `SVGA_REG_IRQMASK` (FENCE_GOAL, ANY_FENCE) | real GPU-done fences for the scheduler | M2 |
| GMR2 (`SVGA_CMD_DEFINE_GMR2`/`REMAP_GMR2`) | let the host read/write guest system memory: allocations outside VRAM, DMA from system memory | M2 |
| SVGA3D (VGPU9): `DEFINE_CONTEXT`, `SURFACE_DEFINE`, `SURFACE_DMA`, shaders, `DRAW_PRIMITIVES`, `PRESENT`/`BLIT_SURFACE_TO_SCREEN` | D3D9 | M2/M3 |
| Hardware cursor (`SVGA_CMD_DEFINE_ALPHA_CURSOR`, cursor bypass 3) | smooth mouse | M3 |
| Command buffers (`SVGA_REG_COMMAND_LOW/HIGH`, contexts 0/1) | lower overhead than the FIFO, needed with guest-backed objects | M4 |
| Guest-backed objects / MOBs, `SVGA_CAP_DX` (VGPU10) | D3D10/11 | M4 |

What we don't need: the VMware backdoor port (`vmport`, `kvm.enable_vmware_backdoor`).
VMware's driver needs it for guestinfo/host messages; our driver only uses the PCI
device. If that holds, the gaming-VM app loses its one root setup step.

## Milestones

**M1 – KMD boots, sets modes, shows the desktop** (in progress)
- DriverEntry → `DxgkInitialize` with every WDDM 1.1 DDI implemented or stubbed.
- StartDevice: PCI resources from `DxgkCbGetDeviceInformation` (port BAR, VRAM BAR,
  FIFO BAR, IRQ), `SVGA_ID_2`, caps, FIFO init, `CONFIG_DONE`.
- One memory segment = VRAM (CPU visible, linear); the memory manager places the
  primary, the GDI shadow surface and staging surfaces in it.
- VidPN: one source, one always-connected monitor (no EDID yet), mode list filtered
  by `SVGA_REG_MAX_WIDTH/HEIGHT` and VRAM size, 1024×768 preferred.
- Scan-out: `SetVidPnSourceAddress` → `SVGA_CMD_DEFINE_SCREEN` at the primary's VRAM
  offset; `Present` (GDI blt/colour fill) runs on the CPU and sends `SVGA_CMD_UPDATE`.
- "GPU" = CPU: DMA buffers carry our own packets; `Patch` resolves allocation addresses
  into a pending record keyed by fence; `SubmitCommand` executes it and reports the fence
  with `DxgkCbNotifyInterrupt` (through `DxgkCbSynchronizeExecution`) + DPC. Paging
  operations (transfer/fill) are done on the CPU in `BuildPagingBuffer`.
- Resize: changing resolution from the Windows control panel works through the VidPN;
  a host-driven resize (window size → guest mode) needs either an EDID with the
  host's size or an escape from a small guest service. Planned after the first boot.
- Exit: Windows 7 boots to the desktop on our driver in test-signing mode; resolution
  changes work; no VMware file anywhere in the guest.

**M2 – UMD D3D9, basic triangles.** `svgaum.dll` with the D3D9 DDI; SVGA3D contexts and
surfaces, fences via `SVGA_CMD_FENCE` + IRQ, GMR2 for system-memory allocations; the
`d3d9test` triangle draws and reads back correctly.

**M3 – Aero/DWM.** D3D9Ex features DWM needs (shared surfaces, flip/present to the
primary via `BLIT_SURFACE_TO_SCREEN`), hardware cursor, vsync interrupt; Halo Online and
Heaven D3D9 as regression games (the old VMware-driver numbers are the baseline).

**M4 – games, D3D10/11.** Command buffers, MOBs/guest-backed objects, a VGPU10 UMD for
D3D10/11; then WDDM 1.3/2.0 for feature level 11 on Windows 10/11.

## Target OS

- **Windows 7 x64 first** (WDDM 1.1 is native there; `vms/w7` test VM).
- Same `.sys` on **Windows 10/11 x64**, which still load WDDM 1.x drivers. Test-signing
  mode works there too, but Secure Boot must be off for test signing (the Windows 11 test
  VM's OVMF has no keys enrolled, so it is already off).
- 32-bit Windows: not planned.

## Toolchain (decided 2026-12-02): build on Linux

**Chosen: clang-cl + lld-link on Linux with Microsoft's WDK headers and libraries**
(option a). Option b (WDK/EWDK inside a Windows VM) was not needed.

- `guest/driver/fetch-wdk.sh` downloads Microsoft's official NuGet packages from
  nuget.org: `Microsoft.Windows.WDK.x64`, `Microsoft.Windows.SDK.CPP`,
  `Microsoft.Windows.SDK.CPP.x64` (10.0.26100.6584), checks each against the SHA-512
  nuget.org lists, and unpacks them into `cache/wdk/` (git-ignored). Never committed.
- `guest/driver/ci-headers.py` makes a symlink view of those headers with the case
  aliases Microsoft's `#include`s expect (Linux file names are case-sensitive).
- `guest/driver/build.sh`: `clang-cl /kernel` with the WDK `km`/`shared` headers as
  system includes, `DXGKDDI_INTERFACE_VERSION=0x2005` and `NTDDI_VERSION=WIN7`, linked by
  `lld-link /driver /subsystem:native,6.01` against `ntoskrnl.lib`, `displib.lib`
  (`DxgkInitialize`), `BufferOverflowK.lib` (GS entry point) and `ntstrsafe.lib`. All
  imports exist in Windows 7's kernel. `guest/driver/kmd/portio.c` supplies the port I/O
  intrinsics clang doesn't implement.
- Host packages: clang, lld, llvm (already installed), python3 with `cryptography`
  (installed). No mingw needed.
- Signing: `osslsigncode` (not in Arch's repos; build it from source into a work
  directory, or `yay -S osslsigncode` from the AUR) for the embedded Authenticode
  signature, and our `guest/driver/sign/mkcat.py` to build and sign the catalog (no
  Windows tool can run here). `osslsigncode verify -catalog` checks the result.

## Test plan

1. **Build and sign on the host:** `guest/driver/fetch-wdk.sh` (once), then
   `SIGN=1 OSSLSIGNCODE=/path/to/osslsigncode guest/driver/build.sh`. Output in
   `guest/driver/out/`: `svgavgpu.sys` (test-signed, SHA-1 Authenticode so Windows 7
   without SHA-2 updates accepts it), `svgavgpu.inf`, `svgavgpu.cat`, `svgavgpu-test.cer`,
   `svgavgpu.pdb`. The test key stays in `cache/testsign/`.
2. **Guest install** with built-in tools only (`guest/driver/install/install.cmd`, as
   Administrator): `bcdedit /set testsigning on`; `certutil -addstore Root` and
   `TrustedPublisher` for the test certificate; `pnputil -i -a svgavgpu.inf` on Windows 7
   (`pnputil /add-driver svgavgpu.inf /install` on 10/11); reboot. pnputil is the built-in
   devcon equivalent. `uninstall.cmd` removes it again.
3. **Debug output:** every log line goes to `DbgPrintEx` and to I/O port 0x402. Start QEMU
   with `-chardev file,id=dbg,path=.../svgavgpu.log -device isa-debugcon,iobase=0x402,chardev=dbg`
   and the driver's log appears on the host with no debugger, no serial set-up and no
   conflict with Windows' own COM port driver. For a real kernel debugger: `-serial`
   to a pipe + WinDbg/kd over serial (Windows 7 has no KDNET).
4. **What to check per milestone:** device status in Device Manager (Code 43/52/10
   explain load/sign/start failures), `C:\Windows\inf\setupapi.dev.log` (install),
   the debugcon log (DDI calls, mode sets), QMP screenshots, `dxdiag` (driver model,
   DDI version). Test VMs are qcow2 overlays on a clean snapshot, so a broken driver
   costs nothing.
5. **Fallback if the display stays black:** Safe Mode or "Last Known Good" uses the
   inbox VGA driver; or boot the overlay with `-vga std` (the driver doesn't load on a
   different PCI ID) and run `uninstall.cmd`.

## Open questions

- Does Windows 7 accept a WDDM 1.1 driver without a user-mode driver for the desktop
  (GDI through CDD only)? M1 assumes yes (no `UserModeDriverName` in the INF); if not,
  a stub UMD that fails `OpenAdapter` cleanly comes forward from M2.
- Is `DxgkDdiSubmitCommand` called at DIRQL on Windows 7? The driver handles both
  (logs the IRQL of the first fence).
- vmvga ignores `SVGA_SCREEN_BLANKING` (keeps the last picture); fine for M1.
- Release signing (attestation/EV certificate) is out of scope while this is a pet
  project; test-signing mode is the plan.
