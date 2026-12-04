# Our own Windows guest driver

Status (2026-12-02): **milestone 1 done**: Windows 7 SP1 x64 boots to its desktop on our own
kernel-mode driver (1024×768, screen object, no VMware file in the guest). Next: the
D3D11 path for Chupathingy (see "Plan for Chupathingy"). Code: [`guest/driver/`](../guest/driver/).

![Windows 7 desktop and Start menu on our own driver](own-driver-win7-desktop.jpg)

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
│   │ D3D11 / DXGI                          │      │  FIFO / command buffers    │
│ d3d11.dll + dxgi.dll runtime              │      │  SVGA3D → D3D9/D3D11 calls │
│   │ D3D10/11 UMD DDI                      │      │      │                     │
│ svgaum.dll  (our UMD, milestone 3)        │      │  DXVK-native → Vulkan      │
│   │ SVGA3D command streams in DMA buffers │      └──────▲─────────────────────┘
│ dxgkrnl (WDDM scheduler + memory manager) │             │ SVGA II PCI device
│   │ DxgkDdi* calls                         │             │ (15AD:0405)
│ svgavgpu.sys (our KMD, milestone 1 done) ─┼─────────────┘
└───────────────────────────────────────────┘ BAR0 ports, BAR1 VRAM, BAR2 FIFO
```

**Kernel-mode miniport (KMD), `svgavgpu.sys`.** A WDDM 1.1 display miniport
(`DXGKDDI_INTERFACE_VERSION_WIN7`), i.e. the full WDDM model with a GPU scheduler
and video memory manager, not a display-only driver (KMDOD needs WDDM 1.2 = Windows 8).
It owns the SVGA device: ID negotiation, FIFO, VRAM segment, modes and scan-out,
fences, and later GMRs/MOBs and SVGA3D context/surface ids.

**User-mode driver (UMD), `svgaum.dll`** (milestone 3). Implements the D3D10/11 UMD DDI
and translates it into SVGA3D DX (VGPU10) commands, which vmvga already maps to D3D11 on
DXVK; shader bytecode passes through. It hands command streams to the KMD as DMA buffers
through the runtime's `pfnRenderCb`. The first workload is Chupathingy's Direct3D 11
renderer (see "Plan for Chupathingy"). The D3D9 DDI work in `guest/umd-shim` remains a
reference if a D3D9 UMD is ever wanted.

**Why WDDM 1.1 first:** simplest model that still gives D3D11 (and DWM) on Windows 7,
and the same binary loads on Windows 10/11 (they still accept WDDM 1.x drivers: our
tests with VMware's 9.17 driver ran on Windows 11 as WDDM 1.1). WDDM 1.3/2.0 (needed for
D3D11 feature level 11 on Windows 10+, and for DX12 later) come after the D3D11 path
works on Windows 7.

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

The test workload is **Chupathingy** (the Halo CE port) running in the Windows VM
(owner, 2026-12-02), so the user-mode side follows its renderers, not D3D9 games.

**M1 – KMD boots, sets modes, shows the desktop: DONE (2026-12-02, Windows 7 SP1).**
- DriverEntry → `DxgkInitialize` (interface `WIN7`); StartDevice reads the PCI resources
  (port BAR, VRAM BAR 128 MB, FIFO BAR 2 MB, IRQ), negotiates `SVGA_ID_2`, sets up the FIFO
  (vmvga: caps 0xcdf6ffff, FIFO caps 0x3d7, screen objects, max 2560×1600); 20 modes.
- One VRAM memory segment (CPU visible); primary, GDI shadow and staging surfaces live there.
- VidPN: one source, one always-connected monitor without EDID, 1024×768 preferred.
- Scan-out: `SetVidPnSourceAddress` → `SVGA_CMD_DEFINE_SCREEN` (screen 0, backing in
  `SVGA_GMR_FRAMEBUFFER` at the primary's VRAM offset) + `SVGA_CMD_DEFINE_GMRFB`; every
  update is `SVGA_CMD_BLIT_GMRFB_TO_SCREEN`.
- "GPU" = CPU: `Present` (GDI blt/colour fill from CDD's shadow surface) writes our packets
  into the DMA buffer, pre-patched with the allocation list's current addresses;
  `Patch` fixes them in place when allocations moved; `SubmitCommand` finds the buffer
  (remembered from Patch, else `MmGetVirtualForPhysical`), runs it on the CPU, and reports
  the fence (`DxgkCbNotifyInterrupt` via `DxgkCbSynchronizeExecution`, then the DPC).
  Paging (transfer/fill) runs on the CPU in `BuildPagingBuffer`.
- Not yet: resolution changes from the control panel and host-driven resize (needs testing /
  an EDID), hardware cursor, interrupts (fences complete synchronously), Windows 10/11.

**Status 2026-12-03 (branch `own-driver-d3d11`):** on Windows 7 SP1 + all updates +
KB2670838 (D3D11.1 runtime), `D3D11CreateDeviceAndSwapChain` succeeds at **feature level 11_0
on our UMD**; d3d11test runs its whole sequence (states, resources, RTV, VS/PS, clear, draw,
present, copy, map) into logging stubs, so nothing is drawn yet. KMD: command buffers, object
tables and a DX context self-test work against vmvga. The DDI call sequence of the triangle is
in "Bring-up findings" below; implementing those calls is the next step.

**First D3D11 triangle: DONE (2026-12-03).** d3d11test on Windows 7 SP1 (+ updates, KB2670838)
draws and presents a correct triangle at feature level 11_0 through our KMD + UMD; readback via
staging Map is exact (centre 00ff00, corner 0000ff).
![d3d11test on our own driver](own-driver-d3d11-triangle.jpg)

**M2 – KMD 3D plumbing.** What the VGPU10 (DX) command set needs on vmvga: real fences
(`SVGA_CMD_FENCE` + IRQ), command buffers (`SVGA_REG_COMMAND_LOW/HIGH`), guest-backed objects
(MOBs, `SVGA_CAP_GBOBJECTS`), allocations backed by guest memory, DX context ids, an
escape/UMD-private channel. Also: modes from the control panel, host-driven resize, cursor.

**M3 – D3D11 UMD, first triangle.** `svgaum.dll` (x64; `svgaum32.dll` later) with the
D3D10/11 user-mode DDI (`d3d10umddi.h`) on WDDM 1.1, emitting SVGA3D DX commands. Feature
level 10_0 first, then 11_0 (the host path already runs FL 11_0 through DXVK D3D11 with
VMware's UMD, see [windows11.md](windows11.md)). DXGI present to the primary. Exit:
`guest/d3dtest/d3d11test` draws and reads back correctly.

**M4 – Chupathingy on D3D11 in the VM.** Windows 7 x64 with KB2533623 (the later
`04-net48` snapshot), Chupathingy from the project's CI artifacts, the owner's own Halo CE
data, `display.renderer = "d3d11"`. Exit: a map loads and plays; picture compared with a
host run.

**M5 – speed, Windows 10/11, DWM.** Performance (no per-call FIFO syncs, IRQ-driven), the
same driver on Windows 10/11, DWM/Aero if wanted (Windows 7's DWM uses D3D10.1, which the
same UMD can offer).

## Plan for Chupathingy (2026-12-02)

What Chupathingy's Windows build can draw with (`github/chupathingyce`, `docs/builds.md`,
`docs/settings.md`, `port/linux/src/sdl_platform.c`):

| Renderer | Setting | State | Needs from the guest |
|---|---|---|---|
| OpenGL (own renderer, `d3d8_gl.c`) | `"gl"`, default | most mature: every platform, picture checks | OpenGL **4.5 core**, falls back to **3.3 core** (the "legacy" path) |
| Direct3D 11 via bgfx | `"d3d11"` | "for testing", 64-bit only, falls back to GL | D3D11 (feature level 10/11) |
| Vulkan via bgfx | `"bgfx"` | "for testing", 64-bit only | a Vulkan driver |

No D3D9 renderer, so the D3D9 UMD plan is dropped.

**(a) Our own D3D11 UMD on SVGA's VGPU10 path (recommended).**
- Shaders need no compiler: the D3D runtime hands the driver SM4/SM5 bytecode, and the
  VGPU10 command set takes the same token format (`VGPU10ShaderTokens.h`); the UMD wraps it
  in `SVGA_3D_CMD_DX_DEFINE_SHADER` and binds it. vmvga already turns VGPU10 into D3D11 calls
  on DXVK and has run FL 11_0 (Unigine Heaven) with VMware's UMD, so the host side is proven.
- The work is DDI plumbing: ~150 entry points (resources, views, state objects, input
  layouts, draws, queries, map/unmap, DXGI present) mapping to DX commands one-to-one.
- Size, our code: KMD M2 additions ~4–6k lines; UMD ~15–25k lines. Rough effort: a few
  weeks of agent work to a first triangle, a few months to "Chupathingy plays well".
- Risk: Chupathingy's D3D11 path is the less tested one (bgfx, "testing"); its bugs would be
  ours to find too. Fixing them upstream is Chupathingy work, separate from the driver.

**(b) Our own OpenGL ICD.** Chupathingy's best path, but a from-scratch OpenGL 3.3/4.5 core
driver means the whole GL state machine **plus a GLSL compiler** to VGPU10 tokens, plus the
WGL ICD interface. Size: easily 60–100k+ lines; many months to years. Not realistic as the
first target.

**(c) Other routes.**
- *GL on top of our D3D11 driver inside the guest*: ANGLE (Google, BSD) implements OpenGL ES
  on D3D11. Chupathingy already has a GLES 3 renderer (Android), so a Windows build using
  GLES-on-ANGLE would run on (a) unchanged. Needs a Chupathingy build option, no driver work;
  worth trying once (a) draws.
- *Vulkan in the guest*: SVGA has no Vulkan; a guest Vulkan ICD would need a new host protocol
  (a different device). Out of scope.
- *Option for the owner, not started: reuse Mesa.* Mesa's `svga` gallium driver (MIT,
  VMware-authored) plus Mesa's WGL frontend gives a complete OpenGL 4.x driver with a GLSL
  compiler for this exact device; Mesa also has a D3D10 UMD frontend (`d3d10umd`, VMware-
  authored, MIT). We would write a Windows WDDM winsys (~3–5k lines) and the build glue. That
  would save many months for OpenGL (path b) and would make the default, most mature
  Chupathingy renderer usable. It conflicts with the current "from scratch, no Mesa/VMware
  code" rule, so it's the owner's call.

**Recommendation:** (a) now; try ANGLE (c) on top of it when D3D11 draws; ask the owner about
Mesa if OpenGL (Chupathingy's default) turns out to be what matters.

**Running Chupathingy in the VM:** the project's own CI build (`gh run download` from
`ChupathingyCE/chupathingyce`) and the owner's Halo CE installer `DUMP/halocesetup_en_1.00.exe`
for the game data, copied only into the VM overlay. Never committed or uploaded. Windows 7
needs KB2533623 (in the convenience rollup → the `04-net48` snapshot).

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

## Bring-up findings (Windows 7 SP1, 2026-12-02)

What it took to get from "compiles" to the desktop. Useful for anyone writing a WDDM driver.
1. **Catalog:** Windows 7's PnP looks catalog members up by tag with a binary search, so the
   members must be sorted by tag (the hash as upper-case hex). The PE member needs the usual
   `SpcPeImageData` (flags `includeResources`, link `<<<Obsolete>>>`). Without these, pnputil
   says "The hash for the file is not present in the specified catalog file" for the `.sys`
   even though the hash is right (`guest/driver/sign/mkcat.py` does both).
2. **INF:** display settings belong in `[DDInstall.SoftwareSettings]` (HKR = the adapter's
   video key), with `UserModeDriverName`.
3. **`DxgkDdiLinkDevice` must not fail:** Windows 7 calls it right after AddDevice when the
   pointer is set; an error makes dxgkrnl remove the adapter (AddDevice → RemoveDevice, no
   StartDevice, desktop stays on VGA with the device reported "OK"). It's optional, so we leave
   it NULL. Found by logging the caller chain as module+offset (`kmd/trace.c`) and looking those
   up in dxgkrnl's public symbols (Microsoft symbol server; symbols not kept in git).
4. **Patch is skipped for most DMA buffers:** dxgkrnl calls `DxgkDdiPatch` only when an
   allocation moved since the driver last saw it. Present must write the current addresses
   from the allocation list itself, and SubmitCommand must work from the DMA buffer's
   physical address.
5. **vmvga screen handoff:** after `DEFINE_SCREEN`, vmvga keeps showing the old VGA picture
   until a full-screen `BLIT_GMRFB_TO_SCREEN` arrives; `SVGA_CMD_UPDATE` doesn't end it.
6. `DxgkDdiSubmitCommand` runs at DISPATCH_LEVEL on Windows 7 (logged), and
   `DxgkCbSynchronizeExecution` works from there.

### Updated Windows 7 and the D3D11 user-mode driver (2026-12-03)

7. **Driver key:** dxgkrnl 6.1.7601.24513 (2019 rollups) reads `UserModeDriverName` from the
   device's driver key (`DpiGetAdapterInfo`); missing there means STATUS_OBJECT_NAME_NOT_FOUND and
   Code 43. The INF now writes the values to the driver key and the video key.
8. **ACPI:** the same dxgkrnl enumerates the adapter's ACPI children
   (`IOCTL_ACPI_ENUM_CHILDREN`, immediate only). vmvga patch 0018 describes the adapter like real
   hardware (`_DOD` + child `DD01`, `_ADR` 0x100) and the driver reports `AcpiUid` 0x100.
9. **UMD names:** `UserModeDriverName` needs one entry per API generation (D3D9, D3D10,
   D3D10.1/11). Windows 7's runtimes open the UMD with the `_7` DDI versions (D3D11 interface
   0xB000B), so `GetSupportedVersions` must list D3D10_0_7, D3D10_1_7 and D3D11_0_7.
10. **FL 11 cap:** the runtime refuses feature level 11_0 unless the shader caps have
    `D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X`
    (DXGI_ERROR_DRIVER_INTERNAL_ERROR otherwise).
11. **vmvga command buffers** are ignored while `SVGA_REG_ENABLE` is 0 (the KMD enables the device
    before its first command buffer).
12. With the Platform Update, DWM opens our UMD through D3D11 too, so a new `svgaum.dll` replaces the
    old one only after a reboot.
13. Method for all of these: log the caller chain as module+offset (kernel and user mode), look
    the offsets up in Microsoft's public symbols, and break on return values with QEMU's gdbstub
    (`work/vgpu-driver/vm/debug-start.sh`; symbols and binaries stay in the git-ignored cache).

14. **Implicit contexts:** a driver that isn't `MultiEngineAware` gets one implicit context per
    device: no `DxgkDdiCreateContext`, and `DxgkDdiRender` receives the *device* handle. Our DX
    context is created per device on its first Render.
15. **Sample mask:** a new DX context's state has sample mask 0, which masks every pixel of a draw
    (clears still work). The UMD must pass the sample mask from `SetBlendState`.
16. **Shader signatures:** append vmvga's signature block (header + entries built from the DDI's
    stage I/O signatures; SVGA semantic names equal `D3D10_SB_NAME`) after the token stream.
17. **Present:** vmvga reads a render target back only through a copy: the UMD copies the back
    buffer into a hidden plain surface, reads that back and asks the kernel to present it (the
    KMD's present blt swaps R/B between RGBA back buffers and the BGRA primary).

### Windows 11 24H2 (build 26100) smoke test (2026-12-03)

18. **Kernel image flags:** Windows 11's loader refuses a native (driver) image whose
    DllCharacteristics has `IMAGE_DLLCHARACTERISTICS_TERMINAL_SERVER_AWARE` (0x8000), which
    lld-link sets by default: `MiObtainSectionForDriver` returns STATUS_CONFLICTING_ADDRESSES,
    IopLoadDriver fails and PnP reports `0xC000026C` (Code 39). Windows 7 doesn't check.
    Fix: link with `/tsaware:no` (build.sh). Found by tracing IopLoadDriver on QEMU's gdb stub
    with the public ntoskrnl symbols. Imports were not the problem (all exported by 26100).
19. With that, our WDDM 1.1 KMD loads on Windows 11 unchanged (DxgkInitialize OK, StartDevice,
    DX context self-test, CommitVidPn, boot spinner on our screen object). Windows 11 does
    *not* reject a WDDM 1.1 driver. dwm.exe and LogonUI.exe open our UMD at FL 11_0 and then
    need DDIs the triangle didn't: BGRA textures with SRV bind (`CreateResource fmt 87` was
    refused), blend/depth/rasterizer/sampler state objects, shader resource views, samplers,
    element layouts, vertex/index/constant buffers, DrawIndexedInstanced, UpdateSubresourceUP,
    CopyRegion, scissor rects. With those stubbed DWM restarts in a loop and logon never shows.
    The same DDIs are what Chupathingy's bgfx renderer needs on Windows 7.
20. Logging: debugcon lines from several CPUs interleaved byte by byte; the KMD now writes each
    line with one `rep outsb` (one KVM exit per line). Per-object logs are capped
    (`SVK_LOG_FEW`). DWM (Window Manager\DWM-1) can write the UMD log only if
    `C:\svgadrv\logs` grants Everyone write. Win11 harness: `scripts/win11-vm.sh` gained
    `VM_GPU=std` (boot without vmvga, e.g. to swap driver files when DWM can't start).

21. **Stale DMA-buffer mappings (bugcheck 0xD1):** Windows 11 frees and re-makes DMA buffers
    often; the KMD's physical->virtual cache returned a dead mapping and `svk_execute` read it at
    DISPATCH_LEVEL. A cached VA is now used only while `MmGetPhysicalAddress(va)` still matches,
    and a full table replaces its oldest entry.
22. **Object ids must be recycled:** sids, MOB ids and DX context ids were never reused; DWM's
    churn (and Chupathingy's) pushed them past vmvga's object tables (4096; `GB-SURFACE
    REJECT reason=OTABLE`/`RANGE`, MOB `otable-write`), after which nothing rendered (d3d11test
    read back zeros). Now a bitmap per kind; a DX context frees its context/cotable/shader MOBs.
23. **Shared resources must not be CpuVisible on Windows 11:** `AllocateCb` for
    `D3D10_DDI_RESOURCE_MISC_SHARED` (DWM, shell: 768x576 BGRA, bind RT|SRV|UAV) returned
    E_INVALIDARG after our CreateAllocation succeeded; without `CpuVisible` it works.
24. **UMD file version:** DXGI reads the UMD's version resource; svgaum.dll now has one
    (`umd/svgaum.rc`). With it a session-0 D3D11 device works too.
25. **Windows 11 DWM still fails (superseded by 38-40):** `CD3DDevice::GetAdapterInfo` (dwmcore) asks
    `IDXGIAdapter::CheckInterfaceSupport` for ID3D10Device1, then ID3D10Device; both fail, so DWM
    caps the adapter at feature level 9_3 and calls `D3D11CreateDevice` with 9_x levels only, which
    needs the D3D9 DDI -> DXGI_ERROR_UNSUPPORTED -> `MilFailFastForHR` (crash id 0x889800b0 =
    "non-AMD/NV/Intel/QCOM driver"). dxgi's check for ID3D10Device1 really creates a D3D10.1
    device (d3d10_1.dll, FL 10_1) on our adapter; for ID3D10Device it needs
    `GetUMDFileNameInfo(KMTUMDVERSION_DX10)`. Next: D3D10.1 device tables in the UMD (reuse the
    D3D11 code) or a D3D9 UMD. Found with WER LocalDumps + public PDBs (dwmcore, dxgi, d3d11).
    The UMD now lists the `D3D10_x` DDI versions but refuses non-D3D11 devices.
26. **Performance (Chupathingy on Windows 7, a10):** ~1 frame/s. Each UpdateSubresourceUP and
    Map flushed and waited for the GPU (about 500 waits a frame). Constant buffer updates now go
    to a ring (8 allocations of 128 KB, a new one after each submission, slots rebound with an
    offset) and NO_OVERWRITE maps skip the wait when VidMm allows it (it refuses IgnoreSync for
    our VRAM segment and refuses to render a locked allocation). Submissions fell from ~500 to a
    few per frame but frames still take ~1.1 s: the cost is elsewhere (vmvga per-draw work or
    the KMD's synchronous command buffers), not profiled yet. The map still presents black
    (even with HALO_GPU_DEBUG_FLAT=1) while the menu draws.

27. **VS/GS output types:** vmvga refuses a shader whose generic output it can't type
    ("SIGNATURE-REJECT ... integer-ambiguous", then "SHADER-REALIZE FAIL reason=dxbc" and a NULL
    input layout). Generic VS/GS outputs are now typed float in the signature block.
28. **Packed signature registers:** HLSL packs variables into one register (a scalar in .x and a
    vector in .yzw); the DDI lists them as separate unnamed entries, vmvga names generic entries by
    order and links VS outputs to PS inputs by those names, so a PS input spanning two packed VS
    outputs read zeros. The UMD now merges generic entries per register (one mask). This did *not*
    fix the black map (see 32).
29. **Blend factors:** D3D10_DDI_BLEND and SVGA3dBlendOp agree only up to SRC_ALPHA_SAT (11);
    D3D's BLEND_FACTOR (14) is SVGA's 12 and the dual-source factors shift likewise. Mapped now.
30. **Performance:** the ~1 s frames were VidMm paging a 64 MB dynamic vertex buffer out of and into
    the 128 MB VRAM segment every frame, each paging buffer submitted ~1 s after it was built
    (KMD call timeline `svk_tl`). With `vgamem_mb=512` (QEMU's maximum) Chupathingy runs the a10
    map at ~45 fps (median 22 ms/frame) and its menu at ~23 fps on Windows 7; host command execution
    (QEMU `VMVGA_PROF=1`, patch 0019) is ~10-30% busy, the KMD spends ~25-35% of wall time spinning
    on command buffers. Object tables grew to 32768 surfaces/MOBs (the map needs >4096; without it
    AllocateCb fails with D3DERR_OUTOFVIDEOMEMORY and the device is removed).
31. **Diagnosis switches** (files in `C:\svgadrv`, read once by the UMD): `trace` (one frame of
    SVGA3D commands every 20 s), `dbg-nodepth`, `dbg-nocull`, `dbg-nostencil`, `dbg-mip0`,
    `dbg-bisect` (draw only the first K indexed draws, K+25 every 3 s), `dbg-nomul` / `dbg-nomul2`
    (skip draws whose blend reads the destination / pure DEST_COLOR multiplies). `dbg-nomul` made
    the Pillar of Autumn appear (textured, unlit by the multiply passes).

32. **Black a10 map, narrowed (open):** the scene renders (with `dbg-nomul` the Pillar of Autumn
    shows, textured). Skipping only the pure multiply passes (src DEST_COLOR, dst ZERO) leaves the
    ship lit but untextured; skipping only the fog-style multiply (write mask RGB, ps reads cb and
    vertex colour) is not enough. So the multiply pass with write mask RGBA, whose pixel shader
    (dumped with `dbg-dumpsh`, disassembled with `work/vgpu-driver/tools/sm4/sm4dis.py`) samples four
    textures with projective texcoords (`div v.xy, v.w`, `sample_b` with a cb bias) and multiplies them,
    outputs zero. Next: check which of its four textures reads black (the per-draw DEFAULT-usage
    BC3 1024x256 textures filled by UpdateSubresourceUP are the first suspects), e.g. by binding a
    known white SRV per slot.

33. **Black a10 map: not the driver (solved).** `dbg-srvdump` (finding 31's switches; logs the pixel
    stage's views, samplers and cb0 for the first RGBA multiply draws and reads each view's top mip back
    before and after a `READBACK_GB_SURFACE`) showed every texture of that pass zero in guest memory *and*
    on the host, and `dbg-white` (binds a white 4x4 2D/cube/3D texture per slot, cycling the slots every
    8 s) lit the scene. The initial data the runtime handed `CreateResource` was already zero (361 of
    367 textures). Cause in Chupathingy: `bg_texture_levels_create` (d3d8_bgfx.inl) makes a mipmapped
    texture from a zeroed DDS and fills the levels with `bgfx_update_texture_*`; bgfx's D3D11 backend
    makes a texture created with data `D3D11_USAGE_IMMUTABLE` unless `BGFX_TEXTURE_BLIT_DST`, and the
    runtime drops `UpdateSubresource` on immutable resources, so the map's bitmaps stayed zero (this
    hits the d3d11 renderer on any GPU, not only ours). Fix: `BGFX_TEXTURE_BLIT_DST` there (Chupathingy
    branch `birchwood-bgfx-d3d11-texture-update`, local). Tested with a two-byte patch of the 0.9.2b
    exe (`chupa/shim/patch_texdefault.py`: Usage DEFAULT in TextureD3D11::create): a10 draws textured.
    BC3 pitch/box handling, SRV mip ranges and sampler translation were fine.
34. **Command buffers in flight (KMD).** Until now every command buffer was waited for in
    `SubmitCommand` (one buffer, spinning at DISPATCH_LEVEL), 25-35% of wall time. vmvga copies a
    buffer's commands when it is submitted and runs its queue (up to 32 per context) in order on its
    own thread, writing `status` into our header last. Now: a ring of 24 buffers; rendering buffers
    are queued without waiting and request `SVGA_IRQFLAG_COMMAND_BUFFER`; the DMA buffer's scheduler
    fence rides on its last command buffer and is reported from the ISR's DPC when the device
    finishes it (also polled on each submission and by a 1 ms backup timer). Set-up paths still
    wait (shader upload, contexts); surface define/destroy are queued too (later commands that use a
    surface come after it in the in-order queue). The KMD drains the ring before CPU work on memory
    the device may still use: paging transfers/fills, the present blit, preemption, StopDevice.
35. **Allocation list lookups (UMD):** `ref_sid` searched the submission's allocation list for every
    resource reference; a resource now caches its slot per submission.
36. **Chupathingy runs out of surface ids after ~2-3 minutes (open):** live resources grow ~150/s on
    a10 (UMD counter `live` in the timing line, KMD `surfaces` in `cb timing`) until vmvga's 32768
    surface ids (`SVGA3D_MAX_SURFACE_IDS`) are used up, then `AllocateCb` fails
    (D3DERR_OUTOFVIDEOMEMORY) and the device is removed. VidMm paging also grows with the count
    (tens of thousands of transfers) and the frame rate falls with it.
37. **Numbers (Chupathingy a10 intro, Windows 7, 640x480, 512 MB VRAM):** old KMD (synchronous buffers)
    ~19-20 fps in the 10-40 s window; async ring + queued surface define/destroy + `ref_sid` cache
    ~26 fps there (27.9 fps over 49 s, median 25 ms/frame). KMD time spent waiting: 25-50% -> ~10% (the
    per-frame drain before the present blit; a host-side present would remove it). Host busy 10-30%.

### Windows 11 desktop on our driver (2026-12-03, branch `own-driver-d3d10`; findings renumbered 38-45 when merged)

38. **Finding 25 had the wrong cause.** With the `D3D10_x` versions listed (already in cc4bf6c),
    `IDXGIAdapter::CheckInterfaceSupport` returns S_OK for ID3D10Device1 and ID3D10Device, and
    `D3D11CreateDevice` gives FL 10_1 and 10_0 alone (probe `guest/d3dtest/fltest.c`). On
    Windows 11 dxgi's ID3D10Device1 check is `GetUMDFileNameInfo(KMTUMDVERSION_DX10)` plus a
    `D3D11CreateDevice` at FL 10_1 through d3d11.dll's core; d3d11's `FillAPIVersions` asks a
    FL 10_x device for D3D10_1, D3D10_1_x, D3D10_1_7 and then the same D3D11 DDI versions as
    FL 11_0, so our D3D11 interface serves it. No D3D10 device table is created on this path.
39. **D3D10.0/10.1 device tables anyway** (`umd/d3d10.c`): `CreateDevice` accepts interface
    major 10 and fills `D3D10DDI_DEVICEFUNCS` / `D3D10_1DDI_DEVICEFUNCS` from the D3D11 table.
    91 entries have the same name and type in all three tables and are copied; the rest are
    converted: CreateResource (no ByteStride), CreateShaderResourceView (10.1 lacks BufferEx,
    10.0 cube views have no First2DArrayFace/NumCubes), CreateDepthStencilView (no Flags),
    SetRenderTargets (no UAVs), CreateBlendState (10.0's single blend function),
    ResourceConvert(Region) = copy (region). For runtimes that do open the D3D10 interfaces
    (Windows 7's d3d10core/d3d10_1core).
40. **The real gate: dxgkrnl called our KMD "WDDM 1.0".** `gpuinfo` (KMTQAITYPE_DRIVERVERSION)
    said 1000 although DxgkInitialize gets `DXGKDDI_INTERFACE_VERSION_WIN7`. dwmcore's
    `CD3DDevice::GetAdapterInfo` caps any adapter below 1105 (KMT_DRIVERVERSION_WDDM_1_1) at
    FL 9_3, then `CreateD3D11Device` asks for 9_x levels only -> D3D9 UMD -> fail-fast
    0x889800b0 (that code is only DWM's "not AMD/NVIDIA/Intel/Qualcomm" marker, set before
    the call; the real error is the HRESULT of `D3D11CreateDevice`). Windows 11's
    `DXGADAPTER::Initialize` reports 1105 for a pre-WDDM-1.2 driver only if it has
    `DxgkDdiRenderKm` **and** `DXGK_DRIVERCAPS.PresentationCaps.SupportKernelModeCommandBuffer`
    (adapter+0x978 is the DRIVERCAPS copy, +0x9ac PresentationCaps, bit 2); otherwise 1000. The
    KMD now sets the bit on Windows 8 and later (driver.c, RtlGetVersion); RenderKm logs the GDI
    ops it gets and emits an empty buffer (Windows 11's CDD sent none in our runs). Not on
    Windows 7: its CDD would route GDI drawing to RenderKm, which doesn't draw yet. Found with dxgkrnl's public PDB:
    `DxgkGetDriverVersionNoLock` reads adapter+0xbd4, written only in `DXGADAPTER::Initialize`.
41. **NO_OVERWRITE maps failed on Windows 11** (`Map type 5 -> E_INVALIDARG`, device removed;
    DWM recreated its device ~200 times a minute). VidMm refuses `IgnoreSync` for our VRAM
    segment (as on Windows 7), and the retry reused the `D3DDDICB_LOCK` that the failed call
    had written into, so the plain lock failed too. The retry now starts from a zeroed struct
    (Map and the shadow Unmap). Probe: `guest/d3dtest/maptest.c`.
42. **DWM presents with Flip** (`DXGI_DDI_PRESENT_FLAGS` 0x2, no destination) through a 3-buffer
    swap chain of primaries (`pPrimaryDesc` set, 1024x768 BGRA, bind 0xa8 = SRV|RT|UAV,
    `D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE` 0x20000). Passing our internal shadow
    allocation as the flip source made `PresentCb` fail (E_INVALIDARG, DWM tore its device down
    again). For a flip the UMD now reads the back buffer back into its own allocation (the MOB
    lives in VRAM) and presents that allocation. The KMD's Present also accepts `Flags.Flip`
    (NOP buffer), but Windows 11 never sent one to us.
43. **RotateResourceIdentities** (DXGI slot 5) was a stub, so the swap chain's handles never
    changed allocations. It now rotates the driver data of the resources (keeping each runtime
    handle) and redefines every live RTV/SRV/DSV of a rotated resource against its new surface
    (views remember their define command; the sid field is re-patched).
44. **Emulated flips and the hidden source.** For our WDDM 1.1 driver dxgkrnl doesn't execute
    DWM's flips through `DxgkDdiSetVidPnSourceAddress`: the composed desktop ends up in the GDI
    primary's VRAM (QMP `pmemsave` of 0x80000000 showed the full desktop with taskbar while the
    screen still showed the boot spinner). When DWM takes the source
    (`SetVidPnSourceOwner` -> `ADAPTER_DISPLAY::EnsureGdiOutput` -> `DmmDisablePathsFromVidPnSource`,
    caller chain logged in `SetVidPnSourceVisibility` and resolved with dxgkrnl's public PDB)
    the source is made invisible and stays so. Our present blt skipped the screen update while
    invisible, and vmvga shows VRAM only after an explicit `BLIT_GMRFB_TO_SCREEN`. Fixes: the
    present blt always updates the screen (vmvga can't blank anyway); the KMD marks the screen
    dirty after every DX command stream, and the 60 Hz vsync timer (now running for good once
    started; VsyncOn only gates the CRTC_VSYNC notifications) re-blits the whole screen at most
    30 times a second when dirty, and always while the scan-out is a flipped D3D surface.

45. **Result:** Windows 11 24H2 logs on and shows its desktop composed by DWM on our KMD + D3D11
    UMD (`docs/own-driver-win11-desktop.jpg`), and d3d11test runs in a DWM-composed window next
    to it (`docs/own-driver-win11-desktop-d3d11test.jpg`; readback exact, ~50 frames/s, in the
    user session and in session 0).
    dxgkrnl reports the driver as WDDM 1.1 (KMT version 1105). Still open: the taskbar's
    acrylic background isn't drawn (icons are), the source stays "invisible" in dxgkrnl's view,
    and the screen refresh is a full-screen re-blit (fine at 1024x768, wasteful later).

### Branches merged; surface ids; screen refresh (2026-12-03 evening, `own-driver-d3d11`)

46. **Merge.** `own-driver-d3d10` (Windows 11 desktop) is merged into `own-driver-d3d11`; its
    findings 27-34 are 38-45 above. KMD conflicts were none, but two of its changes run on
    Windows 7 too: the vsync timer now stays on once started (cheap), and the dirty-screen
    re-blit, which Windows 7 doesn't need (its present blt updates the screen), so that one is
    gated to Windows 8+ like the kernel-mode command buffer cap. Retest on Windows 7: d3d11test
    readback exact (~27 frames/s), Chupathingy a10 runs.
47. **Finding 36's cause: deferred destruction.** The D3D11 runtime doesn't call
    `DestroyResource` when the app releases an object; it queues it and destroys queued objects
    only when the driver calls `pfnPerformAmortizedProcessingCb` (core-layer callbacks) or in
    the Flush DDI. Our UMD submits on its own, so the queue was only drained by the app's rare
    Flush: Chupathingy releases ~400 vertex buffers a second (its vertex cache re-converts
    ranges the game rewrites) and live buffers grew past 78,000 in 4 minutes. The UMD now calls
    the callback after the present's and Flush's submissions (DDI boundaries, never nested:
    the runtime calls DestroyResource from inside it). a10: live resources stay ~840 for 5
    minutes (~100,000 destroys), no device-lost.
48. **Buffer heap (UMD suballocation).** Immutable vertex/index buffers up to 64 KB (86% of
    Chupathingy's) live in shared 4 MB buffer surfaces: 256-byte units, first fit from a
    bitmap. The heaps are never written by the CPU: initial data goes into a 4 x 1 MB upload
    ring (locked without IgnoreSync, a chunk used by unsubmitted commands is flushed first) and
    a `PRED_COPY_REGION` puts it into the heap, so a freed range can be reused at once (the
    copy runs after every earlier draw that read it). Vertex/index bindings and copies add the
    buffer's offset; `ref_sid` maps a suballocated resource to its heap. a10 uses 8 heaps for
    ~800 buffers (one surface id each instead of one per buffer). Switch: `dbg-nosuballoc`.
49. **Screen refresh on Windows 11 (superseded by 51).** A DX stream marks the screen dirty only when one of its
    allocations overlaps the scanned-out primary's memory, and the vsync tick re-blits only
    once that buffer's fence has completed (the readback has landed); before, every DX
    stream of any app caused a full-screen re-blit at 30 Hz, possibly before its readback ran.

50. **Retest after the merge (6072a71, host load average ~100-120 from other jobs, so fps are low
    and noisy).** Windows 7: d3d11test readback exact, 532-579 frames in 20 s; a10 ran 330 s with
    no device-lost (live resources flat at ~840; the scripted keys can't leave the cryo room,
    which wants the mouse), 11.7 fps average under that load. **Blood Gulch** (Windows 7): the
    game's system-link test (`HALO_NETWORK_TEST=host:bloodgulch`) needs a network interface and
    a second machine before the lobby starts. The run gives the VM a QEMU user-mode NIC with
    `restrict=on` (no route out), turns Windows Firewall off from the startup script (no prompt)
    and starts a second copy 40 s later that joins over loopback (`vm/chupa-run2.sh`, `JOINER=1`).
    Both copies render Blood Gulch textured on our driver at the same time (screenshot kept locally, not in the repo: game content): host 37.3 fps (median
    26 ms), joiner 40.8 fps over 109 s. Windows 11: desktop with DWM and d3d11test in a window
    (readback exact, 1254 frames in 20 s, was ~50 fps); the session-0 d3d11test run now fails with
    0x887a0022 before the UMD is loaded (it passed in job 426; not chased). Taskbar acrylic still
    missing (DWM logs no failing call; suspects: the backdrop copy/SRV of a rotated back buffer).

### Windows 11 screen updates, OpenResource (2026-12-03 night, `own-driver-d3d11`)

51. **The screen showed whatever sat at the GDI primary's address (root cause of the flaky
    Windows 11 display).** Finding 44 was wrong about where DWM's picture goes: dxgkrnl never
    executes DWM's flips for our WDDM 1.1 driver, and DWM composes into a 3-buffer flip swap chain
    of its own. A per-stream statistic (DX allocations of screen size, by address) showed the three
    buffers at e.g. 0x80000000, 0x833d2000 and 0x836d2000: one of them happened to sit where the
    GDI primary had been (VidMm paged the primary out once DWM owned the source), and the screen
    object was *backed by that VRAM* (vmvga binds its frontend directly to the backing store; the
    blit only signals the update). So the screen showed every third DWM frame at best (a stale
    buffer: d3d11test window and Start menu never appear), and nothing of DWM's at all when that
    address held another allocation (boot "garbage", a half repaint after Start). QMP `pmemsave` of
    the scan-out address matched the screenshot byte for byte. 6072a71's narrower dirty test made
    it worse (and could starve: the dirty fence moved on with every new stream), but the old
    "re-blit after any DX stream" had the same wrong source. Fix: the UMD puts a private
    `SVK_UCMD_FLIP` (the flipped allocation's sid) after the flip's readback; the KMD queues
    (address, pitch, fence), and the vsync tick (30 Hz) shows the newest flip whose fence has
    completed (older finished ones are skipped, unfinished ones wait: no starvation). The screen
    object is now defined **without a backing store**: vmvga keeps its own copy, and
    `DEFINE_GMRFB` + `BLIT_GMRFB_TO_SCREEN` copy into it from the primary (present blts, Windows 7)
    or from the flipped buffer, so nothing on screen depends on what VRAM holds later. Paging
    transfers move the screen's source and queued flips along (`svk_screen_paging`). The KMD logs
    `screen 10 s: flips N shown M ...` on Windows 8+. Result over 7 boots: old build 0 of 3 correct
    (2 garbage for the whole run, 1 frozen), new builds 8 of 8 correct.
52. **OpenResource was a logging stub (taskbar/Start menu background, DWM crashes).** DWM opens the
    shell's and apps' shared surfaces; with the stub, the opened resource's driver data was whatever
    the runtime's memory held. Since the buffer heap (finding 48) that included a random `Heap`
    pointer: DWM's WER dumps (C:\dumps, decoded with a small minidump reader) showed access
    violations in svgaum.dll `ref_sid` and `heap_mark` (from `destroy_resource`), DWM restarting
    up to 3 times per boot, often right when the Start menu opened. `OpenResource` now fills the
    resource from the creator's `SVK_ALLOC_INFO` (allocation private data: size, format,
    mips/layers, bind flags; DXGI format and dimension derived), marks it `Opened`, and
    `DestroyResource` doesn't deallocate an opened allocation. With it the taskbar background, the
    Start menu (acrylic) and window title text draw (`docs/own-driver-win11-startmenu.jpg`), and no DWM dump in 4 boots. The session-0 d3d11test
    (0x887a0022 before our UMD loads) is still flaky and not tied to the crashes: it passed in 2
    of these 4 boots.
53. **Numbers (Windows 11, d3d11test windowed, frames in 20 s; host load average from other
    agents' jobs in brackets):** old build 1947 (25-30), 1930 (18-24), 2106 (10-15); flip fix
    only 1797 (19-27), 1829 (19-24), 1966 (27-34), 1733 (22-27); flip fix + OpenResource 2103
    (15-20), 1913 (15-19), 1913 (18-20), 1826 (24-29); session 0 2040 and 2019 when it ran. The
    copy per shown flip (a full 1024x768 blit at most 30 times a second) is not measurable
    against the load noise.

### Session 0, device-side present blts, DWM rate, formats (2026-12-04, `own-driver-d3d11`)

54. **Session-0 d3d11test 0x887a0022: Windows behaviour, not the driver.** A probe
    (`guest/d3dtest/swapprobe.c`, 30 attempts a second apart from a session-0 job) showed the state
    is fixed per boot: in failing boots session 0 has *no display device at all*
    (`EnumDisplayDevicesW` returns nothing), `IDXGIAdapter::EnumOutputs(0)` returns
    `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`, and every window swap chain (blt and flip model) fails
    the same way; device creation itself always works (the UMD log shows CreateDevice, then
    DestroyDevice without a back buffer: the earlier note "before our UMD loads" was wrong).
    Microsoft documents exactly this: "If you call this API in a Session 0 process, it returns
    DXGI_ERROR_NOT_CURRENTLY_AVAILABLE" (IDXGIAdapter::EnumOutputs). The boots where session 0
    *did* see `\\.\DISPLAY1` are the exception: our adapter starts at about the time smss creates
    sessions 0 and 1 (StartDevice 33.8 s, session-0 csrss 33.4 s, session-1 csrss 33.9 s in one
    boot), and session 0 sometimes picks up the display. In dxgi.dll the HRESULT also comes from
    `NTStatusToHResult` for STATUS_NOT_SUPPORTED, which sent us looking at our KMD first; nothing
    there differed between good and bad boots. Tried and dropped: making the adapter start earlier
    with the service's Start = 0 (boot) or 1 (system): DxgkInitialize runs but AddDevice never
    comes (boot stalls, or Code 31), so the INF keeps Start = 3. **Fix (test):** `d3d11test off`
    renders into a render-target texture with D3D11CreateDevice and no window or swap chain
    (what a service can do in session 0); the session-0 job uses it and runs the window version
    only for information. Result: see finding 58.
55. **Present blts on the device (Windows 8+).** Windows 11 gives a windowed blt-model swap chain
    a 32-bit *staging* standard allocation as the present destination (DWM reads it on the CPU).
    Until now the UMD copied the back buffer into a shadow, read it back into guest memory, and
    the KMD's Present copied shadow -> staging on the CPU, after `svk_cb_drain` waited for the
    device to go idle: with d3d11test at ~100 presents a second the KMD spent 70-75 % of its time
    in those waits (1.4-1.5 s per 2 s, ~95 waits/s), at DPC level. Now (UMD on Windows 8+, no
    destination resource): the UMD passes the back buffer itself; the KMD gives the staging
    allocation a B8G8R8A8 render-target surface over its own VRAM the first time
    (`proxy_surface`, destroyed with the allocation) and queues `DX_PRESENTBLT` (format
    conversion R8G8B8A8 -> B8G8R8A8) plus `READBACK_GB_IMAGE_PARTIAL` of the dirty box behind the
    app's rendering: no wait, no CPU copy. Present blts into a guest-backed surface do the same
    without the readback. Swap chain buffers (bind PRESENT) now also get the shader-resource bind
    so PRESENTBLT can sample them. Windows 7 (destination = GDI primary) keeps the CPU path. KMD
    waits fell to 15-25 % (they are paging and other syncs now); the window shows the right
    picture (red with a green triangle, `docs/own-driver-win11-d3d11test-deviceblt.jpg`).
56. **DWM composes ~8 times a second while a blt-model window presents** (conclusion below wrong, it *was*
    ours: our Map waits made each DWM frame slow, and the "0 ms" timings were a measuring bug; findings 63-66).
    Measured with the KMD's 2-second screen statistics (flips queued/shown, vsync notifications,
    presents): vsync notifications run at ~60/s (one per 16 ms timer tick, `ControlInterrupt`
    turns them on once and never off), DWM flips 50-60 times a second during its own animations
    (logon, Start menu), but only 7-10 times a second while d3d11test presents ~100 times a second
    into the staging surface, and DWM updates the window's texture only ~3-4 times a second
    (`lock-update` in the UMD timing). Removing the KMD waits (finding 55) and showing every
    flip on every tick did not change that rate, and DWM spends no time in our UMD (every callback
    0 ms), so the limit is in Windows' legacy redirection of blt presents for a WDDM 1.1 driver
    (dxgkrnl -> staging -> win32k -> DWM), not in our vsync, fences or the flip copy. Getting
    DXGI to hand DWM the back buffer directly (redirected/flip presents, WDDM 1.2+) is the next
    step for this. The flip copy itself now runs on every vsync tick (was every second tick):
    DWM's own frames reach the screen at up to ~60/s (shown 40-50/s at host load 200+).
57. **Formats of flips and DXGI Blt.** Full-screen DXGI keeps the app's R8G8B8A8 back buffer and,
    before each flip, Blts it into a B8G8R8A8 primary it creates in the display mode's format
    (seen with `d3d11test fs`). `dxgi_blt` did that with `PRED_COPY_REGION`, which can't convert
    between format groups; it now uses `DX_PRESENTBLT` whenever formats or sizes differ (also
    stretches, linear filter). Flips themselves: `SVK_UCMD_FLIP` is only sent for primaries
    (created with `pPrimaryDesc`): a windowed flip-model swap chain's screen-sized buffer would
    otherwise have replaced DWM's picture; a primary in any other layout than BGRX/BGRA
    (R8G8B8A8, 10-bit, FP16) is converted with `DX_PRESENTBLT` into a per-buffer B8G8R8A8 copy
    that is read back and shown instead. Also fixed: the UMD never freed its present shadow
    allocations (one leaked per swap chain buffer).
58. **Mode changes.** After `SetVidPnSourceAddress` for a new mode the KMD showed the GDI primary,
    which on Windows 8+ holds an old picture (DWM owns the source). Once DWM's flips have been
    seen, the screen now waits up to ~1 s for DWM's next flip and only then falls back to the
    primary (DWM gone). `modetest` (800x600 and back, from the job) shows the right desktop in
    both modes; a screenshot taken in the gap is black instead of the old desktop.
    **Numbers** (Windows 11, 9 boots, host load average 180-370 from other agents' game runs, so
    all fps are low): the session-0 offscreen run passed with an exact readback in all 7 boots that
    reached the job (2 boots didn't get that far in 240 s under that load); the session-0 window
    swap chain passed in 1 of them. Windowed d3d11test 1454-1838 frames in 20 s (1826-2103 at load
    15-30 before), full screen 961-1690. Desktop, taskbar and Start menu right in every boot, no
    DWM dump. Windows 7 Blood Gulch (host, joiner running): 38.8 fps, median 22 ms over 56.5 s at
    load 217-281 (40.1 at load 6-28 before).

**DDI sequence of d3d11test (the triangle), in order:** CheckCounterInfo, CheckFormatSupport,
CheckMultisampleQualityLevels; CreateBlendState / DepthStencilState / RasterizerState / Sampler
and their Set*; stage Set* calls; CreateResource (back buffer), CreateRenderTargetView,
CreateVertexShader, CreatePixelShader, CreateResource (vertex buffer); per frame
SetRenderTargets, SetViewports, ClearRenderTargetView, IaSetTopology, VsSetShader, PsSetShader,
Draw, DXGI Present; then ResourceCopy + StagingResourceMap/Unmap for the readback. Each maps to
one or two SVGA3D DX commands (`svga3d_dx.h`).

### WDDM 1.2, GDI surfaces, what limits DWM (2026-12-04 afternoon, `own-driver-d3d11`)

Host load average 150-390 all afternoon (other agents' game runs): every rate below is depressed, and the
emulated vblank itself only reached 22-48 a second. DWM rate = the KMD's DWM flips per second (finding 56),
measured with the job `w11/jobs/tpl-dwm` (d3d11test in the user session: blt model, blt with `vsync`, blt
capped at 60 (`cap`), flip model (`flip`), full screen; uptime markers in the job log, `w11/dwm.sh`).

59. **WDDM 1.2 on Windows 8+ (KMD).** Built against the Windows 8 DDI headers (`DXGKDDI_INTERFACE_VERSION`
    0x300E) and registered with `DXGKDDI_INTERFACE_VERSION_WIN8` only on Windows 8+ (RtlGetVersion);
    Windows 7 keeps `DXGKDDI_INTERFACE_VERSION_WIN7` and the Windows 7-sized `DXGK_DRIVERCAPS` (528 bytes
    there, 544 with WDDM 1.2) and `DXGKRNL_INTERFACE` (copied by its `Size`). Service value `SvkWddm11 = 1`
    (or `KMD_DEFS=-DSVK_FORCE_WDDM11`) keeps 1.1. What dxgkrnl needed, from the WDDM 1.2 feature pages
    (mandatory: preemption, per-engine TDR, PnP stop with display hand-over, rotation, container id):
    `DxgkDdiStopDeviceAndReleasePostDisplayOwnership` (legacy SVGA framebuffer in the current mode, black),
    `DxgkDdiSystemDisplayEnable/Write` (bugcheck screen into that framebuffer), `QueryDependentEngineGroup`,
    `QueryEngineStatus`, `ResetEngine` (fails: dxgkrnl falls back to an adapter reset), `GetChildContainerId`;
    caps `PreemptionCaps` = DMA buffer boundary, `SchedulingCaps.PreemptionAware` + `MultiEngineAware`,
    `FlipCaps.FlipOnVSyncMmIo`, `SupportNonVGA`, `SupportSmoothRotation`, `SupportPerEngineTDR`,
    `SupportDirectFlip`, and **`WDDMVersion = DXGKDDI_WDDMv1_2`**: without that last one dxgkrnl accepted the
    Windows 8 interface but still reported KMT driver version 1105 (1.1); with it 1200. Two bugs on the way:
    `DXGKARG_CREATEDEVICE.pInfo` shares a union with `Flags` and must not be written by a MultiEngineAware
    driver (bugcheck 0x3B in SvkCreateDevice, caught with a hardware breakpoint on KeBugCheckEx through
    QEMU's gdbstub, `w11/tools/bugcheck-catch.sh`); MMIO flips come through `SetVidPnSourceAddress` (fast
    path: no new screen object, shown from the next vblank). The D3D11 runtime keeps using our 11.0 DDI
    (OpenAdapter10_2 interface 0xb0011, CreateDevice 0xb000b); no D3D11.1 DDI was needed. Desktop, DWM,
    d3d11test (readback exact) all fine. **DWM's own flips still don't reach the KMD** (no Present with Flip,
    no MMIO SetVidPnSourceAddress: the UMD's SVK_UCMD_FLIP stays the way the screen learns of them).
    **It does not change the blt-model redirection**: d3d11test's presents still go to a CPU staging
    surface (`Present: dst type 3`), DWM rate 3 a second (app 57/s) at load 200-390.
60. **Vblank timer.** A 16 ms KTIMER fires on the 15.6 ms clock tick (alternating 15.6/31.2 ms, ~40 Hz on an
    idle guest). Windows 8.1+ now uses a high-resolution `ExAllocateTimer(EX_TIMER_HIGH_RESOLUTION)` timer
    (16.67 ms period), looked up with MmGetSystemRoutineAddress so Windows 7 still loads the driver (KTIMER
    there). Under this host load the guest still only got 22-48 ticks a second, so its effect isn't
    measurable today.
61. **The staging redirection was ours: GDI surfaces.** The KMD refused
    `D3DKMDT_STANDARDALLOCATION_GDISURFACE` (28 refusals per boot, logged as "type 4"). With GDI hardware
    acceleration claimed (`SupportKernelModeCommandBuffer`, finding 40), that makes Windows keep every window's
    redirection bitmap in system memory, so DXGI presents a windowed blt-model swap chain into a CPU staging
    surface. `kmd/gdi.c` (build with `KMD_DEFS=-DSVK_GDI_ACCEL`, off by default) implements GDI surfaces:
    `TEXTURE` = a guest-backed B8G8R8A8 surface over its VRAM that DWM opens and DXGI presents into on the
    device, staging/lookup surfaces = linear VRAM, and DxgkDdiRenderKm's operations (bit blt with ROP3, colour
    fill, alpha blend, stretch/transparent blt, ClearType blend per the formula in Microsoft's
    `DXGK_GDIARG_CLEARTYPEBLEND` remarks) on the CPU engine, with the device copy refreshed after CPU writes
    (UPDATE_GB_IMAGE) and read back before them when the device wrote it. Result: presents go to the window's
    texture on the device (`dst type 4 656x519`), d3d11test runs 244 fps instead of 107, **but DWM still
    composed it 8 times a second**, and the desktop wallpaper/icons and a console window's contents were
    missing (only 14 RenderKm operations in a whole boot: GDI's drawing for those windows goes some other
    way). Kept in the tree, gated off. Tried also: `DriverSupportsCddDwmInterop` instead of GDI acceleration
    (`-DSVK_CDD_INTEROP`): no GDI surfaces asked for, presents still to staging, DWM 9/s.
62. **What limits DWM is not the GPU or the redirection** (right; it was DWM's own frame time, finding 64). Same boot, WDDM 1.2, load 220-330:
    blt model unpaced (app 55 fps) DWM 3.3/s; blt with `vsync` (app 15 fps) 7.3/s; blt capped (app 40 fps)
    2.8/s; **flip model (app 14 fps) 13.3/s, i.e. DWM composes every frame the app hands it**; earlier boots
    the same (baseline WDDM 1.1: blt app 110/s DWM 8/s, flip app 34/s DWM 27-31/s; GDI textures: app 244/s
    DWM 8/s). A light, paced blt-model app gets no more compositions than a flooding one, and moving the
    redirection to the device didn't help either, so it is neither queue contention nor the CPU copy. DWM picks
    up a blt-model window's updates at a few per second by some mechanism we don't serve yet (candidates:
    dxgkrnl's present-history / dirty-region notification for redirected blt presents, which may depend on
    present completion the way DWM's flips depend on vblank addresses). **Flip-model windows already go to
    DWM directly** and are shown at the app's rate, bounded by the emulated vblank (22-48/s under this load).
    Windows 7 is unaffected: Blood Gulch (host + joiner in the VM, Win11 VM running alongside, load 146-224)
    host 27.6 fps, joiner 39.4 fps over ~45 s, KMD on the WDDM 1.1 interface.

### What really limited DWM: the UMD's map waits (2026-12-04 evening, `own-driver-d3d11`)

Host load average 290-360 the whole evening (other agents' game runs). Method new this session: ETW in the
guest (job `w11/jobs/tpl-etw`: `logman` with Microsoft-Windows-DxgKrnl, -Win32k and -Dwm-Core while a
d3d11test window runs, `tracerpt` to CSV in the guest, `w11/tools/etwframes.py` / `etwtl.py` on the host).

63. **No "present history" notification was missing.** What Microsoft documents: in windowed mode with DWM,
    DXGI either Blts the back buffer into a surface shared with DWM (`BltDXGI` with `DXGI_DDI_ARG_BLT_FLAGS.Present`,
    "DXGI Presentation Path"; the runtime ties its present history token to the driver's next command
    buffer, so the UMD must answer that Blt with exactly one `pfnRenderCb`: the WLK "WDDM PresentHistory"
    test), or presents through dxgkrnl, which turns it into a `DxgkDdiPresent` blt into the window's
    redirection surface. The public WDK (10.0.26100 `d3dkmddi.h`) has **no** present-history interrupt, no
    `PresentHistoryTokenCompleted` DDI and no token in `DXGKARG_PRESENT`; `DXGK_PRESENTFLAGS.RedirectedFlip`
    is WDDM 2.0 only, `DXGK_SUBMITCOMMANDFLAGS.RedirectedPresent` is informational. Tokens are dxgkrnl's
    own (`D3DKMT_PRESENTHISTORYTOKEN`, read by DWM with `D3DKMTGetPresentHistory`) and complete when the
    present's DMA buffer completes (our DMA_COMPLETED). The trace confirms it: d3d11test's presents are
    model `D3DKMT_PM_REDIRECTED_BLT` with flags `Blt|RedirectedBlt` (DxgKrnl Present_Info), every one gets a
    PresentHistoryDetailed_Start and is handed to DWM 1-3 ms later (PresentHistory_Info from DWM's
    `DxgkGetPresentHistory`), ~61 a second for the capped app. The `pfnBlt` Present path is now honoured
    anyway (one submission per such Blt, without amortized processing inside the runtime's call).
64. **DWM's own frames took 50-640 ms.** Per DWM frame (Dwm-Core frame events) the trace shows ~53 render
    submissions from DWM's composition thread, each preceded by allocation locks that block
    (`VIDMM_BEGINCPUACCESS_WAIT`, `DXGK_BLOCK_THREAD_WAIT_ON_DMA_REFERENCE`): 27 frames in 6 s with the blt
    window, 43 with the flip window, the same ~53 submissions either way. Our UMD log for DWM: 13001 of 16000
    submissions were "map" flushes. Cause: `Map(WRITE_DISCARD/NO_OVERWRITE)` of a dynamic buffer flushed the
    command buffer and locked the allocation, i.e. waited for the device to finish everything queued, once per
    map; DWM (D2D) maps small dynamic vertex/constant buffers dozens of times a frame. Only buffers of 256 KB
    and up had a shadow. Finding 56's "DWM spends 0 ms in our UMD" was a measuring bug: `SVU_TIMED` took the
    start time as a function argument after the timed call (unspecified order; clang evaluated the call
    first), so every callback timing read 0 ms. Fixed (comma operator).
65. **Fix: every dynamic buffer maps a write-watched system-memory shadow**; Unmap sends the written pages
    through the upload ring (`upload_to`, a 1 MB chunk + `PRED_COPY_REGION` into the buffer in stream order),
    so neither Map nor Unmap waits for the device. The upload ring moves to its next chunk after every
    submission (8 chunks), so its lock only waits for work 8 submissions back. Two bugs were found on the way
    by **host GPU hangs** (radv: "context is lost. This context is guilty of a hard recovery", the
    guest then logs "cb N: no completion"; twice, both in the Windows 11 desktop start-up, never on Windows 7;
    which of the two caused them is not proven; both are fixed and the three Windows 11 boots after that ran clean):
    - the old shadow code used a `static` page list for `GetWriteWatch`; harmless while only big buffers had
      shadows, but DWM maps from several threads, so ranges raced into garbage and the device copied past a
      buffer's end. Now per call; the written range is clamped to the buffer's bytes (`Info.Width`; `Info.Size`
      of a typed buffer is 4x larger) and `upload_to` refuses any copy past the end of its destination.
    - **the constant-buffer ring reused slices that were still bound** (an older bug): a buffer
      updated once went into a ring slice and stayed bound to it; 8 submissions later the slice was
      overwritten by other data, and draws read that. Chupathingy updates its buffers every frame, so it never
      showed; DWM's per-visual constants don't change. Now each ring update also copies the data into the
      buffer itself, a chunk's generation is bumped when it is reused, bound buffers in it are rebound to their
      own copy, and `bind_cb` never binds a stale slice. Dynamic constant buffers don't use the ring at all
      (upload copy into the buffer, bindings unchanged).
66. **Result** (Windows 11, WDDM 1.2, job `tpl-etw`, host load 310-375; emulated vblank 35-39/s under that load):

    | DWM compositions (KMD flips/s) | before (etw1, f0d4515, load 289-341) | after (p3-1, 33dc4c1) |
    |---|---|---|
    | blt-model window, unpaced | 4.6 | **32.2** |
    | blt-model window, capped at 60 | 9.4 | **31.7** |
    | flip-model window | 15.9 | **39.3** |
    | vblank notifications | 34-39 | 35-39 |

    DWM now composes on every vblank it gets; under this load that is ~35 a second, on an idle host the
    16.67 ms timer should give ~60 (not measurable today). Per DWM frame (ETW): render submissions 53 -> 3,
    no `WAIT_ON_DMA_REFERENCE` blocks left; what remains is DWM waiting for its flip queue (vsync). Flip-model
    d3d11test presented 769 frames in 20 s (387 before). fps of the blt app itself are not comparable at
    this load (it is now throttled by DWM's present queue instead of running free).
    Windows 7 (no DWM change, but the same UMD paths: Chupathingy maps dynamic buffers every frame),
    Blood Gulch host + joiner in one VM: 32.9 / 51.7 fps with the first version (load ~300, Win11 VM running
    alongside), 37.1 / 36.3 fps with the final one (load 300-325); before: 27.6 / 39.4 at load 146-224.

67. **Checks on the WDDM 1.2 build** (33dc4c1, job `w11/jobs/tpl-checks`, one boot, load 320-390): session-0
    offscreen d3d11test exact readback (7424 frames/20 s), session-0 window swap chain worked this boot
    (581 frames, readback exact), user-session window exact, `modetest` 800x600 and back (both
    `ChangeDisplaySettings` 0, right desktop in both modes). **Hand-over to the Basic Display Driver**
    (`pnputil /disable-device`): dxgkrnl calls `DxgkDdiStopDeviceAndReleasePostDisplayOwnership`, we report
    1024x768, pitch 4096, X8R8G8B8 at the start of VRAM; Windows shows the adapter as Code 22, DWM keeps
    running (same process), and the Basic Display Driver draws a correct desktop *into VRAM* (pmemsave of the
    framebuffer: wallpaper, icons, taskbar), but **the screen shows a garbled picture** (the right bytes
    scanned with the wrong layout) until the adapter is enabled again. So our side of the hand-over works;
    vmvga's scan-out after `ENABLE` with `CONFIG_DONE` set and no screen object is not the plain legacy
    framebuffer we describe (open; look at the patched vmvga's legacy hand-off path, `vmsvga_try_commit_mode`
    / FB_OFFSET). `pnputil /enable-device`: our driver starts again, desktop and d3d11test right (526
    frames, readback exact), no DWM dump.

68. **GDI surfaces again, with the fixed UMD** (`KMD_DEFS=-DSVK_GDI_ACCEL`, job `w11/jobs/tpl-gdi`, load 335-407):
    blt-model d3d11test presents into the window's GDI texture on the device, 1636 frames/20 s (816 without
    GDI surfaces at load 310-375: not comparable at this load, but the old ~2x holds), DWM composes it 16-20
    times a second at a vblank rate of 24-27 (was 8/s). **Still not correct**: the wallpaper and the desktop
    icons stay black (taskbar, windows and console fine); an ETW trace with DxgKrnl's Cdd/Resource keywords
    while explorer restarts shows no failing GDI-surface call of ours (VidMm placement "failures" are only its
    hinted-segment pass). Only a handful of DxgkDdiRenderKm operations ever arrive (finding 61), so the
    desktop's drawing goes some other way into the non-CPU-visible TEXTURE (likely needs CPU access or
    `D3DKMDT_GDISURFACE_EXISTINGSYSMEM`, which requires a cache-coherent aperture segment we don't have).
    Kept off by default.

## Open questions

- Windows 7 runs the desktop without a user-mode driver (GDI through CDD only), with
  `UserModeDriverName` naming a DLL that doesn't exist yet. D3D and DWM fail to open the adapter
  until M3.
- vmvga ignores `SVGA_SCREEN_BLANKING` (keeps the last picture); fine for M1.
- Release signing (attestation/EV certificate) is out of scope while this is a pet
  project; test-signing mode is the plan.
