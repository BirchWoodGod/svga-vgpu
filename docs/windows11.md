# Windows 11 guest

The Windows 7 path (driver 7.14 + the `w7xum9.dll` shim) is in
[guest-setup.md](guest-setup.md). This page covers Windows 11 on the same
stack: how to set it up, what was tested (2026-11-30), and what is still
open.

![D3D9 test on Windows 11](win11-d3d9test.jpg)

## Results (2026-11-30)

Windows 11 Pro build 26300 (`Win11_x64_en-us_26300.iso`), RX 7900
host, QEMU 11.1.1 + vmvga v1.03 + patches 0001–0014 (0016 since 2026-12-02), `vgpu=11`.

| Test | Result |
|---|---|
| Unattended install (UEFI + Secure Boot firmware, swtpm TPM 2.0, no NIC, local account) | **Works**, ~25 min to the desktop, no clicks. `guest/win11/autounattend.xml`. Windows Setup is happy with the TPM and with Secure Boot *capable* (keys not enrolled). |
| Display during setup | vmvga through OVMF's GOP, then Basic Display at 1024×768. |
| VMware SVGA 9.17.11 driver via `pnputil /add-driver vm3d.inf /install` | **Installs live**, no reboot needed: "VMware SVGA 3D", 9.17.11.4, status OK. |
| Desktop (DWM) on the driver | **Works.** |
| D3D9, 32-bit and 64-bit (`guest/d3dtest/d3d9test`) | **Works.** HAL device, VS/PS 3.0, a clear + triangle read back with the right pixels, ~370–400 fps of a trivial frame. |
| D3D9 formats the shim adds | Still missing in 9.17: FOURCC `NULL` render target, DXT1/DXT5 **volume** textures. Present: INTZ, DF16, DF24, ATI1, ATI2, FP16/FP32 targets. The ported shim adds them (below). |
| D3D11, default settings | Only feature level 9_3 (dxdiag: DDI 9Ex, WDDM 1.1, FL 9_3/9_2/9_1). |
| D3D11 with `WIN11_D3D11=1` (patches 0012–0014, opt-in) | **Feature level 11_0 on "VMware SVGA 3D"**: dxdiag *WDDM 1.3, DDI 11.2, feature levels 11_0, 10_1, 10_0, 9_3, 9_2, 9_1*; `d3d11test` compiles SM 4.0 shaders, draws, reads back the right pixels. D3D9 still works in that mode. Details below. |
| Real workloads: Unigine Heaven 4.0, Valley 1.0 (D3D11 and D3D9, `WIN11_D3D11=1`) | **Run, no crashes.** D3D11 correct incl. tessellation: Heaven 42.5 fps, Valley 28.7 (1024×768 medium). D3D9 46.7 / 36.7; its missing sky was a vmvga clear bug, fixed by patch 0016. See "Real workloads" below. |
| WDDM 2.0 with `WIN11_WDDM2=1` (patch 0017, opt-in, 2026-12-02) | **Works**: no more Code 43; dxdiag *WDDM 2.0, DDI 11.3*, FL 11_0; d3d11test and d3d9test correct, Heaven D3D11 and D3D9 run through. See "WDDM 2.0 Code 43" below. |
| QEMU stability | Crashed once (SIGSEGV in `qmp_screendump`) while the guest switched modes during setup: fixed in **patch 0011**. 55 screenshots through a boot afterwards: no crash. |

![D3D11 test on Windows 11](win11-d3d11test.jpg)

### D3D11: root cause and fix (2026-11-30)

Three things stood between VMware's 9.17.11 driver and D3D10/11 on vmvga.
Each was found by measurement in the guest (`guest/d3dtest/gpuinfo.c`
queries `D3DKMTQueryAdapterInfo` and the D3D11 runtime;
`guest/d3dtest/umdprobe.c` is a logging pass-through registered in the
D3D10/11 `UserModeDriverName` slots) and by disassembling the driver.

1. **The miniport's WDDM mode.** `vm3dmp.sys` offers its WDDM 1.3/2.0
   modes (the ones with the D3D10/11 DDI) only when `SVGA_REG_CAP2` has
   `SVGA_CAP2_VIDEO_BLT` (0x10000). Everything else it checks is there:
   Windows ≥ 10, `SVGA_CAP_DX`, `CMD_BUFFERS_2`, `GBOBJECTS`, CAP2 `DX3`,
   `CB_MAX_SIZE_4MB`, `OTABLE_PTDEPTH_2`, devcaps `DXCONTEXT` and
   `MAX_FORCED_SAMPLE_COUNT`, config keys on by default. vmvga doesn't set
   VIDEO_BLT (it implements none of the video commands behind it).
   **Patch 0013** `VMVGA_CAP2_EXTRA=0x10000` adds it.
   - WDDM 2.0 then failed with **Code 43** after start: dxgkrnl wants the
     FlipOnVSyncMmIo flip cap, which the driver reports only with its HP
     command queue. Fixed by patch 0017 (opt-in, `WIN11_WDDM2=1`); see
     "WDDM 2.0 Code 43" below.
   - **WDDM 1.3** works: `VMVGA_GUESTINFO="svga.wddm.enableWDDMv2_0=FALSE;svga.wddm.enableWDDMv1_3=TRUE"`
     (patch 0012). The adapter is OK, dxdiag DDI 11.2, but feature levels
     still 9_x because of 2 and 3.
2. **The D3D10/11 user-mode driver rejects vmvga's format caps.**
   `vm3dum64_10.dll` (reached through `vm3dum64_loader.dll`'s
   `OpenAdapter10_2` → `OpenAdapterWrapper`) computes the feature level it
   offers from a table of devcap requirements (four tiers, 11_1 to 10_0,
   ~110 entries each; at 0x180061950 in 9.17.11). Six D3D10 formats were
   below what every tier requires:

   | devcap | VMware/required | vmvga (DXVK on RADV) |
   |---|---|---|
   | 148–151 `DXFMT_R32G32B32_{TYPELESS,FLOAT,UINT,SINT}` | 0xe1 / 0x1e3 (incl. VOLUME 0x80) | 0x61 / 0x163 |
   | 198 `DXFMT_R8G8_B8G8_UNORM`, 199 `DXFMT_G8R8_G8B8_UNORM` | 0xe3 | 0 |

   vmvga starts from VMware's masks and drops bits DXVK's
   `CheckFormatSupport` doesn't confirm (RGB32 3D textures and the packed
   4:2:2 formats aren't supported there). So the UMD's
   `GetSupportedVersions` returned **0 DDI versions** and
   `3DPIPELINESUPPORT` 0, and the runtime used 10level9 through the D3D9
   UMD. **Patch 0014** `VMVGA_DEVCAP_OVERRIDE="148=0xe1,149=0x1e3,150=0x1e3,151=0x1e3,198=0xe3,199=0xe3"`
   reports VMware's values. The UMD then reports 7 DDI versions (10.0 to
   11.x) and pipeline levels 10_0/10_1/11_0. This claims support the host
   doesn't have: a guest that really creates an RGB32 volume texture or an
   R8G8_B8G8 resource can fail on the host. Real fix for later: emulate
   those formats in vmvga (e.g. RGB32 3D as RGBA32, 4:2:2 via conversion).
3. **DXGI's adapter cache.** `HKLM\SOFTWARE\Microsoft\DirectX\{adapter}\MaxD3D11FeatureLevel`
   (keyed to the driver version) still said 0x9300 from the D3D9-only
   mode, so the D3D11 runtime returned `DXGI_ERROR_UNSUPPORTED` for 10_0+
   without calling the UMD at all. Delete it once
   (`guest/win11/enable-d3d11.ps1`); it isn't rewritten with the wrong
   value afterwards.

**How to use:** `WIN11_D3D11=1 scripts/win11-vm.sh start` sets 0012–0014's
variables; run `guest/win11/enable-d3d11.ps1` in the guest once. Opt-in
and experimental for now: the D3D10/11 path of vmvga (VGPU10/11 → DXVK
D3D11) is tested with `d3d11test` and with Unigine Heaven and Valley (below,
"Real workloads").

Also tried: driver 8.17.03 on Windows 11 (WDDM 1.1, FL 9_3; its miniport
only goes up to WDDM 1.2), the UMD config keys `enableDX11DDI`,
`enable10_1FeatureLevel`, `enable11FeatureLevel`, `enableDX11_1_DDI`
(no effect on the outcome).

### WDDM 2.0 Code 43: fixed with the HP command queue (2026-12-02, patch 0017, opt-in)

**Root cause (found):** dxgkrnl refuses the adapter, not the device.
Microsoft-Windows-DxgKrnl-Admin event 549: *Adapter start failed ... status
STATUS_INVALID_PARAMETER, reason StartAdapter_AddAdapterFailed*. A DxgKrnl
ETW trace across `pnputil /restart-device` (`guest/win11/wddm2-diag-job.ps1`)
says why: **"Driver reports WDDM version 2.0 or higher but does not support
FlipOnVSyncMmIo cap. The caps value is 0x34"**, then *Failed to create
ADAPTER_RENDER*. 0x34 = FlipInterval | FlipIndependent | DdiPresentForIFlip
(`DXGK_FLIPCAPS`); bit 0x2 FlipOnVSyncMmIo is missing. The miniport's own
start succeeds, and vmvga sees no bad command (OTables, MOBs and GART are set
up, then torn down after dxgkrnl's refusal). Microsoft's docs don't list this
as a WDDM 2.0 requirement; this Windows build (26300) enforces it.

**What changes the flip caps (black-box, guestinfo and device caps only):**

| Input | Flip caps |
|---|---|
| default (VIDEO_BLT via 0013) | 0x34 |
| `svga.wddm.enableDWMVSync=TRUE` (log: "VSync Flip for DWM is on") | 0x34 |
| `vsyncThread=TRUE; flipImmediateOnHSync=TRUE; ipiLegacySync=TRUE` | 0x74 (adds FlipImmediateOnHSync, so caps are config-derived) |
| every CAP2 bit (`VMVGA_CAP2_EXTRA=0x1ffff`; log: "Frame Type is on") | 0x34 |
| SVGA_CAP_HP_CMD_QUEUE (`patches/vmvga-wip/cap-extra-probe.patch`, `VMVGA_CAP_EXTRA=0x20000000`) + `enableHPQueue=TRUE`, before 0017 | not measured: the driver turns its HP queue on, submits on command-buffer **context 1**, vmvga fails it (it only had context 0) and Windows hangs at boot |
| the same with **patch 0017** (`VMVGA_HP_QUEUE=1`) | FlipOnVSyncMmIo present: **adapter starts as WDDM 2.0**, no Code 43, no DxgKrnl 549 |

**Why the HP queue (from the miniport, `vm3dmp.sys` 9.17.11 Win10 build).**
The DRIVERCAPS code sets `FlipCaps.FlipOnVSyncMmIo` from the config key
`svga.wddm.flipVSyncMmIo` (on by default) only when three things hold:
`svga.wddm.directFlip` is on (default), a driver-internal flag (device
extension +0x48e8) is clear (it is here), and its internal "HP Queue" flag is set. That flag ("WDDM HP Queue is
on" in its log) needs `SVGA_REG_CAPABILITIES` bit 29
`SVGA_CAP_HP_CMD_QUEUE` **and** `svga.wddm.enableHPQueue`. Other bits of
`FlipCaps`: 0x4 FlipInterval from `enableVSync`, 0x8 from
`flipImmediateMmIo`, 0x1 from `flipVSyncNoWait`, 0x10 from
`flipIndependent`, 0x40 from `flipImmediateOnHSync`. So no other device
cap or guestinfo key can supply 0x2.

**Patch 0017** (`patches/vmvga/0017-hp-command-queue.patch`): with
`VMVGA_HP_QUEUE=1` vmvga advertises `SVGA_CAP_HP_CMD_QUEUE` and implements
command-buffer context 1 (`SVGA_CB_CONTEXT_1`, `SVGA_CB_CONTEXT_MAX` = 2): a
second queue with its own 32-buffer limit, serviced ahead of context 0
(prepended buffers first within each context), accepted by the device
context's `START_STOP_CONTEXT` and `PREEMPT`. Without the variable nothing
changes (context 1 is rejected as before).

**Use:** `WIN11_WDDM2=1 scripts/win11-vm.sh start` (0012–0014 as for
`WIN11_D3D11=1`, plus `VMVGA_HP_QUEUE=1` and guestinfo
`svga.wddm.enableHPQueue=TRUE`, without the WDDM 1.3 switch).

**Results** (2026-12-02, same VM, host busy with other jobs, load ~8):

| Test | WDDM 2.0 (`WIN11_WDDM2=1`) | WDDM 1.3 (`WIN11_D3D11=1`, same build) |
|---|---|---|
| Device | OK, dxdiag *WDDM 2.0, DDI 11.3*, FL 11_0…9_1 | OK, WDDM 1.3, DDI 11.2 |
| `d3d11test` 64-bit | FL 11_0, correct readback, 2398 frames / 20 s | FL 11_0, correct readback, 2164 frames / 20 s |
| `d3d9test` 32/64 | correct readback | correct readback |
| Heaven D3D11 medium | 35.0 / 34.1 fps (two boots), ran to the end, no errors (frames not inspected) | 37.5 fps, correct (screenshot) |
| Heaven D3D9 medium | 40.6 fps, correct (screenshot: sky present) | – |

Default settings with the 0017 build (no preset): unchanged, WDDM 1.1 / DDI
9Ex / FL 9_3, d3d9test 32/64 correct.

WDDM 2.0 is ~7–10% slower in Heaven D3D11 here (34–35 vs 37.5 fps; noisy
host, one run per boot, all below the idle-host 42.5), so WDDM 1.3 stays the
recommended D3D11 mode; WDDM 2.0 matters for software that requires it.
GPU scheduling stays off (dxdiag *DriverSupportState: AlwaysOff*); DX12 has
no UMD (D3D12 isn't offered by the 9.17 driver in any mode). WDDM 2.0
mode is opt-in and experimental like the rest of the D3D11 path.

## The shim on Windows 10/11 (works, 2026-11-30)

`guest/umd-shim` now builds `w7xum9.dll` (32-bit) and `w7xum9x64.dll`
(64-bit) and installs both on Windows 7 and 10/11. Tested on Windows 11
build 26300 with 9.17.11 and the diagnostic build (`SHIM_DIAG_FORMATS=1`),
with `guest/d3dtest/d3d9test` in both bitnesses:

| | without shim | with shim |
|---|---|---|
| FOURCC `NULL` render target: create, bind with a D24S8 depth buffer, clear, draw | `CreateTexture` fails (`D3DERR_INVALIDCALL`) | all calls OK |
| DXT1 volume texture: create (managed), fill solid red, sample at the screen centre | `CreateVolumeTexture` fails | centre pixel reads back `ff0000`: the data reaches the host through vmvga |
| DXT5 volume texture (CheckDeviceFormat) | no | yes |

DWM, LogonUI, Explorer and the shell load the 64-bit shim (Direct3D
feature level 9_x uses the D3D9 driver interface) and run normally.

What changed:
1. **Target path.** On Windows 10 1709+ the adapter's `UserModeDriverName`
   and `UserModeDriverNameWow` hold full DriverStore paths (three identical
   entries, `...\FileRepository\vm3d.inf_amd64_<hash>\vm3dum64_loader.dll`
   / `vm3dum_loader.dll`). `install.ps1` and the shim accept a target only
   if it is a plain `vm3d*` name (Windows 7, system directory) or a
   `vm3d*.dll` directly inside
   `%SystemRoot%\System32\DriverStore\FileRepository\vm3d.inf_amd64_<hash>\`
   (no `..`, no further separators, no streams). WOW64 doesn't redirect
   DriverStore, so the same path works for 32-bit. Targets:
   `HKLM\SOFTWARE\win7ext\umdshim` `Target9` (32-bit) and `Target9x64`.
   On Windows 11 the `Control\Video\{guid}\NNNN` keys mirror the Class
   key, so only the Class key is written.
2. **CreateResource2.** Windows 11's D3D9 runtime (version 0x11000 for
   programs, 0x5002 for LogonUI) creates every resource through
   `pfnCreateResource2` (slot 128 of `D3DDDI_DEVICEFUNCS`); the old
   `CreateResource` hook alone never fires. The shim hooks slot 128 when
   the runtime version is ≥ 0x3004 (Windows 8) and the driver filled it.
   `D3DDDIARG_CREATERESOURCE2` is `D3DDDIARG_CREATERESOURCE` plus `Flags2`
   at the end (checked against the WDK 10.0.26100 `d3dukmdt.h`), so the
   same handler serves both.
3. **64-bit.** `HKEY_LOCAL_MACHINE` is now sign-extended
   (`(HKEY)(intptr_t)(int)0x80000002`; zero-extended it is an invalid
   handle on Win64), `INVALID_HANDLE_VALUE` likewise, `memcpy`/`memset`
   take `size_t`, and pointer logging no longer truncates through casts.
   The other structures already used pointer-sized members as the WDK
   does (checked: `D3DDDIARG_OPENADAPTER`, `D3DDDI_ADAPTERFUNCS`,
   `D3DDDIARG_GETCAPS`, `D3DDDIARG_CREATEDEVICE`).
4. Install: `powershell -ExecutionPolicy Bypass -File install.ps1
   [-Bits 32|64|both]` (default both), then **reboot**; `-Uninstall`
   restores the original lists.

Not re-tested on Windows 7 after the port (no Windows 7 VM since the
wipe); the plain-name path there is unchanged in logic.

## Real workloads: Unigine Heaven 4.0 and Valley 1.0 (2026-11-30)

Free benchmarks from Unigine's own server (`assets.unigine.com/d/Unigine_Heaven-4.0.exe`,
SHA-256 497865a0…0e5f, unsigned; `Unigine_Valley-1.0.exe`, 312b2a43…ed75,
signed by UNIGINE LLC), downloaded inside the guest over `VM_NET=user`,
installed silently (`/VERYSILENT /DIR=C:\bench\...`). Both are **32-bit
only** on Windows, so only the 32-bit shim matters. They aren't in the repo.
Runs are automated with `guest/bench/bench-job.ps1` (a `runs.txt` per
job): Unigine's own benchmark mode (`-extern_define PHORONIX,...`), which
plays the fixed camera path once (Heaven 261 s, Valley 189 s) and writes
average fps to `%USERPROFILE%\<Heaven|Valley>\log.html`. 1024×768
windowed, quality medium, no AA, Heaven tessellation off unless noted.
Host Ryzen 9 7950X + RX 7900 XT (RADV), guest 4 vCPUs / 8 GB, QEMU 11.1.1 +
vmvga + 0001–0015, `WIN11_D3D11=1` unless noted.

| Benchmark | API | Driver mode | Shim | fps (2nd run, warm) | Rendering |
|---|---|---|---|---|---|
| Heaven, medium | D3D11 (FL 11_0) | WDDM 1.3 | – | **42.5** (1st run 37.3) | correct (sky, fog, DoF, shadows) |
| Heaven, high + tessellation normal | D3D11 | WDDM 1.3 | – | 22.1 (cold, single run) | correct, tessellation works |
| Heaven, medium | D3D9 | WDDM 1.3 | no | **46.7** (45.9) | no sky dome (see below); fixed by patch 0016 (2026-12-02) |
| Heaven, medium | D3D9 | WDDM 1.3 | yes | **43.5** (40.6) | same |
| Valley, medium | D3D11 | WDDM 1.3 | – | **28.7** (27.2) | correct (sky, clouds, rain, sunset) |
| Valley, medium | D3D9 | WDDM 1.3 | no | **36.7** (35.6) | distant/sky scenes washed out |
| Valley, medium | D3D9 | WDDM 1.3 | yes | **38.5** (36.5) | same |
| Heaven, medium | D3D9 | WDDM 1.1 (no preset) | yes / no | 17.6 / 21.5 (single runs) | same as WDDM 1.3 |
| Valley, medium | D3D9 | WDDM 1.1 (no preset) | yes / no | 16.4 / 24.7 (single runs) | same |

No crashes, no Unigine errors, no Windows application/display errors in
any run. Patch 0015 reported **no** use of the six overridden formats, so
these programs don't depend on support we only pretend to have.

**Measurement notes.** The first run of each API after a QEMU start (or
with an empty shader cache) is 10–50% slower: DXVK compiles pipelines as
new shaders show up. The first round of runs (D3D11 Heaven 35.9, D3D9
Heaven 28.2/32.9, Valley 13.0/13.5/23.0) was also made with the NIC on,
right after installing software, likely with Windows Update / Defender busy
in the background; those numbers aren't comparable and are superseded by
the table. Second runs agree within ~3%. The WDDM 1.1 rows are single runs
(the shim one with a freshly emptied shader cache), so their shim/no-shim
difference isn't meaningful.

**Host load** (warm runs, `top` sampled every 15 s): RX 7900 busy ~21%
(~12% idle, it also drives the host desktop), QEMU main thread ~36%, each
vCPU ~19%. Nothing saturated: as on Windows 7 (performance.md), the limit
is serialization between guest and vmvga, not GPU or CPU throughput.

**What the driver modes mean for D3D9.** With `WIN11_D3D11=1` (WDDM 1.3),
VMware's 9.17 D3D9 driver no longer emits VGPU9 commands: it translates
D3D9 to the DX (VGPU10) command set, which vmvga runs on DXVK's D3D11. That
path is **1.5–2.2× faster** than WDDM 1.1's VGPU9 → DXVK D3D9 path
(Heaven 46.7 vs 21.5, Valley 36.7 vs 24.7; the WDDM 1.1 numbers are single
runs). A side
effect: vmvga's D3D9-specific fixes (0001–0007) and its frame inspector /
`VMVGA_FPS` (which hook `SURFACE_STRETCHBLT`) aren't used there. In WDDM
1.1 mode neither hook fired either (9.17 doesn't present via StretchBlt).

**Shim.** Both engines create their 2048×2048 shadow maps with the FOURCC
`NULL` render target when the shim offers it (shim log), and use L8 /
X8R8G8B8 / A4R4G4B4 volume textures (not DXT, so the shim's volume
formats aren't needed). With warm caches the shim changes little:
Heaven −7%, Valley +5% (within the spread after a reboot), and no visible
difference. It isn't needed for these two; keep it for games that need
`NULL` or DXT volume textures to work at all (Halo Online).

![Heaven, same scene: D3D11 (left), D3D9 (right)](win11-heaven-dx11-vs-dx9.jpg)

**Fixed (2026-12-02, patch 0016): no sky in D3D9.** In D3D9 Heaven drew no
sky (flat grey-white background where D3D11 has blue sky, clouds and smoke)
and Valley's sky/haze scenes came out washed out, in both driver modes and
with or without the shim.

![Heaven D3D9, same frame: before (left) and after patch 0016](win11-heaven-dx9-sky-before-after.jpg)

*Root cause:* a D3D9 `Clear` of a float or 64/128-bit render target did
nothing. VMware's 9.17 D3D9 driver sends clears as `SVGA_3D_CMD_CLEAR` (in
WDDM 1.3 too, next to the DX commands). vmvga's clear first mirrors the
clear into its CPU shadow of the target and only then clears the DXVK
surface; the colour packer for the shadow only handled normalized formats
of up to 4 bytes per pixel, so for A16B16G16R16F, A32B32G32R32F, R16F,
G16R16F, R32F and A16B16G16R16 the shadow step failed and the whole clear
was dropped (debug trace: `D3D9-CLEAR result cid=0 accel=2 wrote=0`).
Heaven renders into an A16B16G16R16F HDR buffer that it clears to the sky
colour every frame; the sky pixels are never drawn over except by the
scattering passes (multiply by extinction, add in-scattering) and the cloud
layer. Without the clear each sky pixel kept the previous frame's value and
the passes accumulated it towards a flat bright grey. Patch 0016 packs D3D9
clear colours into up to 16 bytes per pixel (normalized channels of any
width, 16/32-bit float channels), so the shadow and the native clear both
run. WDDM 1.1 (VGPU9) goes through the same handler; only WDDM 1.3 was
re-tested, and only with Heaven (Valley, which showed washed-out sky/haze
scenes, likely has the same cause but wasn't re-run).

*How it was found* (tools in `guest/d3dtest`, all diagnostic):
1. A host reference: Heaven D3D9 under Wine (wined3d on llvmpipe, Xvfb)
   draws the sky, also with the VMware vendor/device ID spoofed, so neither
   Unigine's D3D9 renderer nor its GPU detection is at fault.
2. Bisecting Heaven's D3D9 config switches (scattering, sRGB, RGB10A2, HDR,
   Fetch4, hardware shadows, D32F, instancing, volumetrics, vertex floats,
   environment) in the guest: none restored the sky.
3. Small D3D9 tests in the VM, all passing: `skytest` (geometry exactly on
   the far plane, z = w, as Unigine's sky dome), `fmttest` (L8, A8L8, A8, L16,
   A4R4G4B4, X8R8G8B8, A8R8G8B8 2D and volume textures sampled, RGB and
   alpha), `mathtest` (D3D9 shader math rules: 0·∞ = 0 in mul/mad/dp3,
   rsq/log of |x|, exp; assembled at run time with Unigine's d3dx9_42.dll).
4. `d3d9trace32.dll`, a D3D9 proxy placed next to Heaven.exe as d3d9.dll
   (removed again afterwards): one frame of draws with shaders, states,
   textures and constants, and after every draw a few pixels of the render
   target read back. Comparing a sky pixel through the frame in the VM and
   under Wine showed the HDR buffer's `Clear` to the sky colour having no
   effect in the VM.
5. `cleartest` reproduced it for six formats; vmvga's debug trace
   (`VMVGA_DEBUG=on`) showed the failing legacy clear.

`cleartest` before 0016: A8R8G8B8 / X8R8G8B8 OK, the six others keep their
old contents; after: all eight OK (32- and 64-bit).

*Speed:* the fix adds one CPU fill of the HDR buffer (about 6 MB) and the
native clear per frame, nothing measurable. The host was busy with other
work during the 2026-12-02 runs (load average 7–32), so the numbers only
compare runs made close together: Heaven D3D9 benchmark, 1024×768 medium,
`WIN11_D3D11=1`: without 0016 36.4 / 35.8 fps (load ~8–15), with 0016
39.3 / 32.2 (load ~20–28) and 21.1 / 20.8 (load ~31). The 46.7 fps in the
table above was measured on an idle host; re-measure there.

## How to set it up

`scripts/win11-vm.sh` runs QEMU directly (no libvirt), with UEFI, a swtpm
TPM, no NIC, headless; `scripts/qmp.py` takes screenshots and types.
VM files go to `VM_DIR` (default `./vm/win11`, git-ignored).
`VM_NET=user` adds an e1000e card on QEMU's user-mode network (slirp: NAT,
outgoing connections only, no host ports forwarded; the guest can still
reach services listening on the host via 10.0.2.2). `VM_DISPLAY=gtk` opens
a window instead of running headless. Mesa's and DXVK's shader caches go to
`VM_DIR/cache` (`VM_CACHE_DIR`), never to `~/.cache`.

```sh
scripts/build.sh
scripts/win11-vm.sh driver VMware-tools-windows-13.1.5-25544008.iso   # from packages.vmware.com
scripts/win11-vm.sh setup-iso
W11_ISO=Win11_x64_en-us.iso scripts/win11-vm.sh install &
for i in $(seq 20); do scripts/qmp.py key ret; sleep 0.5; done      # "press any key to boot from CD"
scripts/qmp.py shot setup.png
```

Setup installs unattended (`guest/win11/autounattend.xml`: GPT, Windows 11
Pro with Microsoft's generic installation key, which doesn't activate, local
account `svga`/`svga` with auto-logon, no network). At first logon,
`firstlogon.cmd` turns off sleep (QEMU still crashes on S3 resume with
vmvga) and registers `runner.ps1`. That runner runs `\svga\job\job.ps1`
from any CD once per `id.txt`. The first job on the setup CD installs the
driver with `pnputil` and reboots.

Tests: build `guest/d3dtest` (`./build.sh`, clang + lld, no SDK), put the
`.exe`s and `guest/win11/test-job.ps1` (as `job.ps1`) in a directory,
`scripts/win11-vm.sh job DIR`, then `SETUP_ISO=vm/win11/job-DIR.iso
scripts/win11-vm.sh start`. Logs land on the XFER disk:
`mcopy -i vm/win11/xfer.img@@1M '::/logs/*' .`

Notes:
- Arch's `OVMF_VARS.4m.fd` has no keys enrolled (Secure Boot capable, off),
  which Setup accepts. To turn Secure Boot on, enroll Microsoft's keys into
  the VM's `vars.fd` with `virt-fw-vars` (pip `virt-firmware`), including
  the 2023 CAs: the 2011 Microsoft CAs expired in 2026.
- The Tools installer refuses non-VMware hypervisors; `pnputil` is the way.
- Windows 11 may turn on Memory Integrity (HVCI) on new installs; whether it
  is on in this VM wasn't checked (the driver loads either way here).

Not possible on this stack, whatever we do: **D3D12** (VMware's driver has
no D3D12 UMD), **guest OpenGL/Vulkan** (vmvga ignores VMware's GL path), and
games with **kernel anti-cheat** that refuses VMs.

## Owner checklist: testing your own games

For the owner, on their own accounts. Nothing here hides the VM: it shows
up as QEMU/KVM with a VMware SVGA adapter, and that's how it should be tested.

1. **Snapshot first** (VM off): `build/prefix/bin/qemu-img snapshot -c before-games VM_DIR/disk.qcow2`.
   Undo with `-a before-games`.
2. **Disk space.** The disk is 80 GB (~28 GB used). GTA V needs ~120 GB more.
   With the VM off: `build/prefix/bin/qemu-img resize VM_DIR/disk.qcow2 +150G`,
   then in Windows *Disk Management* → right-click C: → *Extend Volume*
   (C: is the last partition, so it extends directly).
3. **Start with network and a window:**
   `WIN11_D3D11=1 VM_NET=user VM_DISPLAY=gtk VM_DIR=... scripts/win11-vm.sh start`
   (`WIN11_D3D11=1` gives D3D11 feature level 11_0; without it games see 9_3 only).
   Log in as `svga`/`svga`; Windows is unactivated (watermark, no other limit
   for this).
4. **Check the GPU:** `dxdiag` → Display: *VMware SVGA 3D*, Feature Levels
   should list 11_0. If it says 9_3, run `guest/win11/enable-d3d11.ps1` once
   as administrator.
5. **Install Steam / Rockstar Games Launcher / EA app** from their official
   sites and log in yourself.
6. **GTA V:** use **GTA V Legacy** (D3D11). *GTA V Enhanced* needs D3D12,
   which VMware's driver doesn't have. Story mode first (no anti-cheat
   session), then GTA Online.
   - GTA Online uses **BattlEye**. If it refuses the VM, write down the
     **exact message and any error code** word for word and take a
     screenshot (`scripts/qmp.py shot` or the gtk window), plus where it
     appeared (launcher, BattlEye window, in game). A refusal is the answer:
     don't try to get around it (that's anti-cheat evasion and can get the
     Rockstar account banned).
7. **Other games:** prefer D3D9–D3D11 titles without kernel anti-cheat
   (see `DUMP/VM-ANTICHEAT-GAMES.md` in the workspace). Battlefield 6 is known
   to refuse VMs (Javelin error 121).
8. **What to report back** for each game: does it start, which API (in-game
   setting or the game's log), fps (in-game counter or Steam overlay),
   visual errors (screenshots), crashes (Windows *Event Viewer* →
   *Application*), and the QEMU terminal output: lines starting with
   `VMVGA: guest uses overridden format` mean the game uses one of the six
   formats `WIN11_D3D11=1` only pretends to support (patch 0015).
9. Shut Windows down normally (Start → Shut down) before closing anything;
   don't use sleep (QEMU crashes on resume with vmvga).

## Product view (gaming-VM app for people leaving Windows)

**What can ship and what the user supplies**

| Part | Licence | Ship it? |
|---|---|---|
| QEMU 11.1.1 + qemu-vmvga + our patches | GPL-2.0 | Yes, as binaries, with the corresponding source (tarball + patches) next to every release. Distro QEMU can't be used: vmvga is an out-of-tree device. |
| DXVK-native | zlib | Yes (keep the licence text). |
| swtpm, OVMF | BSD / BSD-2-Clause-Patent | Use the distro's, or bundle in an AppImage/Flatpak. |
| Our shim, scripts, UI | MIT | Yes. |
| VMware SVGA driver (VMware Tools) | VMware EULA | **No.** The EULA only lets you pass Tools on "when installed in a Guest Operating System" in a VM and calls a Guest OS one "run using the Software" (VMware's products). The app can download the Tools ISO from packages.vmware.com on the user's machine with the user's consent, after showing the EULA. Using it on a non-VMware hypervisor at all is a grey area the owner should get a legal opinion on before a public release. |
| Windows ISO + licence | Microsoft | **No.** User downloads it (Microsoft refuses scripted downloads) and supplies their own key; the app checks the hash. |

**Root steps.** On this host `/dev/kvm` is `0666` (systemd's default);
Debian/Ubuntu ship it `0660 root:kvm`. `kvm.enable_vmware_backdoor` is
read-only at runtime (`0444`), so it needs a module reload or a reboot.
Minimum: **one pkexec'd helper script** that (a) writes
`/etc/modprobe.d/kvm-vmware-backdoor.conf`, (b) adds the user to `kvm` if
`/dev/kvm` isn't world-accessible, (c) reloads `kvm_amd`/`kvm_intel` + `kvm`
if no VM is running, otherwise asks for a reboot (and a re-login for (b)).
If kvm is built into the kernel, it needs `kvm.enable_vmware_backdoor=1` on
the kernel command line instead, which the app should only explain, not
edit. A native package can install the modprobe file itself, which leaves
only the reload/reboot.

**Unattended install.** Generate `autounattend.xml` and put it, with the
extracted driver, the shim and `install.ps1`, on a small second ISO
(`xorriso`); Windows Setup searches removable and CD drives for it.
`windowsPE` pass: GPT partitioning, locale, skip the licence page, key or
none, plus `DriverPaths` pointing at the driver folder (installs the SVGA
driver during setup); `oobeSystem`: a local account and
`HideOnlineAccountScreens`; `FirstLogonCommands`: the shim's
`install.ps1`, `powercfg` sleep off, reboot. TPM: the app starts
`swtpm socket --tpm2` per VM with its state next to the disk image.

**Games that will never work:** those whose kernel anti-cheat refuses
virtual machines (BattlEye in titles that configure it so, including GTA
Online; Riot Vanguard; FACEIT; Ricochet; EA Javelin; some
Easy Anti-Cheat titles; it's per game and changes over time). The app
should say so plainly and not try to hide the VM. Also out: D3D12-only
games and Vulkan/OpenGL-only games (see above). That rules out most new
AAA releases; the realistic target is D3D9–11 games without kernel
anti-cheat.

**Packaging.**
- *Native packages* (AUR first, then deb/rpm via OBS): cleanest. Can ship
  the modprobe file and depend on the distro's swtpm/OVMF/spice.
- *Flatpak*: `--device=kvm` exists (since 0.6.12), `--device=dri` for
  Vulkan with the GL runtime extension for Mesa. It can't write
  `/etc/modprobe.d`; the root step has to be a separate host command the
  app shows (escaping with `flatpak-spawn --host` needs
  `org.freedesktop.Flatpak`, which Flathub rarely accepts). Run QEMU
  directly instead of libvirt (no system daemon in the sandbox).
- *AppImage*: one file with QEMU, DXVK, swtpm, OVMF, SPICE client; Vulkan
  driver and loader from the host. Same root step as Flatpak. Needs FUSE
  (or `--appimage-extract-and-run`).
- Either way the UI should drive QEMU + swtpm itself (QMP socket), not
  libvirt, so nothing system-wide is needed beyond the one root step.
