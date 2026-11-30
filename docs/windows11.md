# Windows 11 guest

The Windows 7 path (driver 7.14 + the `w7xum9.dll` shim) is in
[guest-setup.md](guest-setup.md). This page covers Windows 11 on the same
stack: how to set it up, what was tested (2026-11-30), and what is still
open.

![D3D9 test on Windows 11](win11-d3d9test.jpg)

## Results (2026-11-30)

Windows 11 Pro build 26300 (`Win11_x64_en-us_26300.iso`), RX 7900
host, QEMU 11.1.1 + vmvga v1.03 + patches 0001–0012, `vgpu=11`.

| Test | Result |
|---|---|
| Unattended install (UEFI + Secure Boot firmware, swtpm TPM 2.0, no NIC, local account) | **Works**, ~25 min to the desktop, no clicks. `guest/win11/autounattend.xml`. Windows Setup is happy with the TPM and with Secure Boot *capable* (keys not enrolled). |
| Display during setup | vmvga through OVMF's GOP, then Basic Display at 1024×768. |
| VMware SVGA 9.17.11 driver via `pnputil /add-driver vm3d.inf /install` | **Installs live**, no reboot needed: "VMware SVGA 3D", 9.17.11.4, status OK. |
| Desktop (DWM) on the driver | **Works.** |
| D3D9, 32-bit and 64-bit (`guest/d3dtest/d3d9test`) | **Works.** HAL device, VS/PS 3.0, a clear + triangle read back with the right pixels, ~370–400 fps of a trivial frame. |
| D3D9 formats the shim adds | Still missing in 9.17: FOURCC `NULL` render target, DXT1/DXT5 **volume** textures. Present: INTZ, DF16, DF24, ATI1, ATI2, FP16/FP32 targets. So the shim is still needed for Halo Online-type games. |
| D3D11 (`guest/d3dtest/d3d11test`) | **Only feature level 9_3.** dxdiag: *DDI 9Ex, WDDM 1.1, feature levels 9_3/9_2/9_1*. DXGI names the adapter "Software Adapter". No D3D10/11 DDI, so no DX10/11 games yet (see below). |
| QEMU stability | Crashed once (SIGSEGV in `qmp_screendump`) while the guest switched modes during setup: fixed in **patch 0011**. 55 screenshots through a boot afterwards: no crash. |

### Why D3D11 stops at 9_3

vmvga advertises the DX path (`SVGA_CAP_DX`, `CAP2_DX2/DX3`, devcaps
`DXCONTEXT`, `SM41`, `SM5`) and the host side is up (DXVK D3D11 backend
active). The miniport sees it and logs (over vmport's GuestRPC log channel):
`WDDM SVGA FL11_0 (SM5) support is on`, `WDDM DX10 context is on`,
`WDDM DX cap is on`. It still reports itself as WDDM 1.1 with only the D3D9
DDI. Only legacy SVGA3D commands (SURFACE_COPY, CLEAR) plus DX_PRESENTBLT
were seen.

The driver asks the host for its feature switches as guestinfo keys
(`guestinfo.svga.wddm.enableWDDMv2_0`, `enableDX10`, `enableDX11DDI`,
`enable10_1FeatureLevel`, `enable11FeatureLevel`, `enableDX11_1_DDI`, ...).
vmport answered "No value found" to all of them. **Patch 0012** lets the
host set them (`VMVGA_GUESTINFO="svga.wddm.enableWDDMv2_0=1;..."`). Tried
with `TRUE` and `1`: the driver reads the values (and stops asking for the
v1.3/v1.2 fallbacks) but never logs `WDDM v2.0 enabled.` and still comes up
as WDDM 1.1 / FL 9_3. The driver doesn't call any backdoor command vmport
lacks (no "vmport-unimplemented" lines), so it isn't a hardware-version
query either.

Next steps for D3D11, in order of cost:
1. Find what else the miniport checks before taking the WDDM 2.0 path:
   disassemble the `enableWDDMv2_0` use in `vm3dmp.sys` (strings next to it:
   `WDDM v2.0 enabled.`, `WDDM v2.0 addressing mode is physical.`).
   Likely candidates: a CAP2 bit vmvga doesn't set, `SVGA_REG_` values
   (memory sizes, `SVGA_REG_MOB_MAX_SIZE`), or SVGA_CAP_HP_CMD_QUEUE
   (the log says `HP Queue is off`).
2. Try another driver on Windows 11, e.g. 8.17.03 (Tools 11.3.5, kroese's
   pick for Windows 7/8), to see whether 9.17 is the one holding back.
3. Ask upstream (qemus/qemu-vmvga) whether kroese ever saw FL 10/11 with
   9.17 on Windows 10/11 (posting needs the owner's OK).

## The shim on Windows 10/11

What `guest/umd-shim` needs before it works there (not done yet):

1. **Target path.** On Windows 10 1709+ the adapter's
   `UserModeDriverName`/`UserModeDriverNameWow` hold full DriverStore paths
   (three identical entries: `...\FileRepository\vm3d.inf_amd64_<hash>\vm3dum_loader.dll`
   / `vm3dum64_loader.dll`). `install.ps1` skips them (`$names[0] -like
   'vm3d*'` fails on a path) and `umdshim.c` `target_path()` only accepts a
   plain file name in a 64-character buffer. Accept a path only if it is
   under `%SystemRoot%\System32\DriverStore\FileRepository\vm3d.inf_amd64_`
   (WOW64 doesn't redirect DriverStore), with a ≥ 260-character buffer.
   Target the loader, as the registry does.
2. **CreateResource2.** The Windows 8+ D3D9 runtime calls
   `pfnCreateResource2` (slot 128 of `D3DDDI_DEVICEFUNCS`; `pfnCreateResource`
   is slot 37, as `ddi.h` already has) when the UMD provides it. Hook both;
   `D3DDDIARG_CREATERESOURCE2` starts with the same members as
   `D3DDDIARG_CREATERESOURCE` (plus `Flags2` at the end, per Microsoft's
   docs: check against the WDK header before relying on it).
3. **64-bit.** Windows 11 games are mostly 64-bit, and 9.17's 64-bit UMD
   lacks the same formats. Build the shim for x86-64 too and install it
   into `UserModeDriverName` as well. Two 64-bit bugs to fix first:
   `HKEY_LOCAL_MACHINE` is defined as `(HKEY)(unsigned long)0x80000002`,
   which zero-extends on Win64 (it must be sign-extended,
   `(HKEY)(intptr_t)(int)0x80000002`), and the `(UINT)` pointer casts in the
   log lines truncate.
4. Formats: same additions as on Windows 7 (NULL, block-compressed volume
   textures); `GetCaps` handling should carry over unchanged.

## How to set it up

`scripts/win11-vm.sh` runs QEMU directly (no libvirt), with UEFI, a swtpm
TPM, no NIC, headless; `scripts/qmp.py` takes screenshots and types.
VM files go to `VM_DIR` (default `./vm/win11`, git-ignored).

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
