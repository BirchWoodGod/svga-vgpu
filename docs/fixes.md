# Fixes to qemu-vmvga

Each patch in `patches/vmvga/` starts with a description; this is the
overview, in the order they were found while bringing up Halo Online on
Windows 7 x64 with VMware's 7.14 driver. Patches apply in order to
qemu-vmvga v1.03.

| Patch | Symptom | Cause |
|---|---|---|
| 0001 | ATI1/ATI2 textures mishandled | not treated as block-compressed (speculative render-target creation, texture hints) |
| 0002 | every draw using an ATI2 normal map dropped | D3D9 reports the ATI1/ATI2 lock pitch per pixel row; vmvga expected block rows and rejected every upload |
| 0003 | black main menu | the fixed 512 MiB surface budget ran out while loading; later surfaces refused silently, draws using them dropped. Now a `surface_mb` property |
| 0004 | all instanced level geometry missing | instance buffer declared first became D3D9 stream 0, which may not hold instance data; DXVK rejected it |
| 0005 | DXT5 volume textures empty | guest slice pitch counted pixel rows instead of block rows, so slices were looked for 4x too far and the upload failed validation |
| 0006 | **black 3D world** in a match | the active colour-grading LUT (a 16³ volume texture already on the GPU) never got its data: before a DMA, vmvga reads the GPU copy back, which fails for volume textures. A write covering the whole image now skips the readback |
| 0007 | image crushed, far too dark | `SVGA3D_RS_OUTPUTGAMMA` (the guest's `D3DRS_SRGBWRITEENABLE`) was ignored |
| 0008 | — | debug tooling (frame inspector, counters, profiler), off unless enabled; see docs/debugging.md |
| 0009 | first-person weapon and 33 other draws per frame missing | the 8 MiB per-shader limit was also used as the limit for all shaders together; Halo passes 8 MiB, later shader definitions refused silently |
| 0010 | 31–32 fps | an accelerated clear also clears the CPU shadow, byte by byte: 52% of the main thread. Now row fills at memory speed: 45–52 fps |
| 0011 | QEMU SIGSEGV in a screenshot (`screendump`) while a Windows 11 guest rebooted | vmvga freed or forgot scanout memory (handoff mirror, direct ScreenTarget scanout) while QEMU's console surface still pointed into it; now a placeholder surface is swapped in first |
| 0012 | Windows 10/11 driver 9.17 stays on its D3D9-only path | it reads its feature switches as guestinfo keys over GuestRPC, which vmport never had; `VMVGA_GUESTINFO="key=value;..."` lets the host set them. Not enough yet for D3D10/11 (docs/windows11.md) |
| 0013 | (opt-in) the 9.17 miniport only offers the D3D10/11 DDI with CAP2 `VIDEO_BLT` | `VMVGA_CAP2_EXTRA` ORs extra CAP2 bits in; off by default because vmvga doesn't implement the video commands (docs/windows11.md) |
| 0014 | (opt-in) Windows 10/11 D3D11 stuck at 10level9: VMware's D3D10/11 UMD offers no feature level ≥ 10_0 | six DXFMT devcaps (R32G32B32_*, R8G8_B8G8, G8R8_G8B8) below VMware's values because DXVK doesn't confirm them; `VMVGA_DEVCAP_OVERRIDE` reports chosen values. Claims support the host lacks (docs/windows11.md) |
| 0015 | (diagnostic, active only with 0014's overrides) no way to tell whether a guest program really uses one of the formats 0014 only pretends to support | the first surface defined in each overridden format (and the first 3D one) is reported on stderr: `VMVGA: guest uses overridden format N (devcap M) ...`. Unigine Heaven 4.0 and Valley 1.0 (D3D11, and D3D9 through the DX path) trigger none (docs/windows11.md, "Real workloads") |
| 0016 | Windows 11, Unigine Heaven/Valley in **D3D9**: no sky (flat grey-white), distant scenes washed out | a D3D9 `Clear` of a float or 64/128-bit render target (A16B16G16R16F, A32B32G32R32F, R16F, G16R16F, R32F, A16B16G16R16) did nothing: vmvga mirrors each clear into its CPU shadow first, and that colour packer only knew normalized formats of ≤ 4 bytes, so the whole clear was dropped. Heaven clears its HDR buffer (A16B16G16R16F) to the sky colour each frame; without it the sky kept last frame's value and the scattering passes added up to white. Both driver modes (VMware's 9.17 D3D9 driver sends `SVGA_3D_CMD_CLEAR` in WDDM 1.3 too). Test: `guest/d3dtest/cleartest.c` (docs/windows11.md) |
| 0017 | Windows 11, driver 9.17 in **WDDM 2.0** mode: Code 43 (dxgkrnl: "does not support FlipOnVSyncMmIo cap") | the miniport reports FlipOnVSyncMmIo only with its high-priority command queue (`SVGA_CAP_HP_CMD_QUEUE` + guestinfo `svga.wddm.enableHPQueue`), which submits on command-buffer context 1; vmvga only had context 0 (boot hang). Adds context 1 as a second queue serviced ahead of context 0. Opt-in: `VMVGA_HP_QUEUE=1` (`WIN11_WDDM2=1`). Test: dxdiag WDDM 2.0 / DDI 11.3, d3d11test, Heaven (docs/windows11.md) |

How 0005–0007 were found, as an example of the method: dump every render
target of a frame → G-buffer correct → snapshot after each later pass →
lighting correct → tone-mapping output zero → disassemble its pixel shader
→ its output is a lookup in a volume texture → that texture's CPU copy is
empty → log volume uploads → the upload was rejected, and why.

## Known open issues

- Guest S3 resume crashes QEMU (disable guest sleep).
- Windows 11 with driver 9.17: D3D11 at feature level 11_0 needs the opt-in
  0012–0014 settings (`WIN11_D3D11=1`), which claim VIDEO_BLT and six formats
  vmvga/DXVK don't really support. WDDM 2.0 mode works with patch 0017's
  opt-in HP command queue (`WIN11_WDDM2=1`); without it, Code 43.
  See docs/windows11.md.
- `VMVGA_FPS` and the frame inspector trigger only on `SURFACE_STRETCHBLT`
  presents (Windows 7 / driver 7.14); with driver 9.17 on Windows 11 neither
  fires, in either WDDM mode.
- VMware driver 8.17: Halo Online crashes before its title screen.
- A DWM composition glitch: a dialog showed a magnified icon instead of its
  contents.
