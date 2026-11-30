# Windows 11 guest: plan (2026-11-30, not tested in a guest yet)

The Windows 7 path (driver 7.14 + the `w7xum9.dll` shim) is in
[guest-setup.md](guest-setup.md). This is what a Windows 11 guest needs on
the same stack, what was checked on the host, and what is still open.

## What was checked

| Item | Result |
|---|---|
| OVMF Secure Boot build + swtpm TPM 2.0 + vmvga | Boots to the OVMF screen at 1280×800 through vmvga (`OVMF_CODE.secboot.4m.fd`, `-machine q35,smm=on,vmport=on`, `tpm-crb` on `swtpm socket --tpm2`). OVMF's QemuVideoDxe drives vmvga as a VMware SVGA card, so Windows Setup gets a picture without extra devices. |
| vmvga's D3D10/11 path | Implemented upstream: `vmware_vga_vgpu10.c` / `vmware_vga_vgpu11.c` (~21k lines), `SVGA_CAP_DX`, `CAP2_DX2`, `CAP2_DX3` (vgpu=11 only), SM4.1/SM5 devcaps, translated to D3D11 on DXVK. `vgpu=auto` means 11; `scripts/vm.sh` already defaults to 11. |
| Driver tested by vmvga's author on Windows 10/11 | **SVGA 9.17.11 from VMware Tools 13.1.5** (kroese, qemus/qemu-vmvga issue #566 "Recommended drivers"). For Windows 7/8 he recommends 8.17.03 (Tools 11.3.5). |
| That driver's INF (`vm3d.inf`, Win10 variant inside `VmVideo.cab`) | `DriverVer 06/01/2026,9.17.11.0004`; matches `PCI\VEN_15AD&DEV_0405&SUBSYS_040515AD&REV_00`, which is exactly what vmvga presents (vendor/subsystem 15AD:0405, rev 0). Windows 10 1709+ only. The UMDs are installed in the DriverStore and registered through loaders: `UserModeDriverNameWow = <DriverStore>\vm3dum_loader.dll` (three entries, the same loader each time). The `VM3D_SVGA3` section is for VMware's newer SVGA3 device (DEV_0406), which vmvga is not. |

## Does Windows 11 need VGPU10 first?

No, and it doesn't have to be built: vmvga already has it. On Windows
10/11 the driver uses two paths at once:

- **D3D10/11 (DWM, modern apps, DX10/11 games)** go through `vm3dum_10.dll`
  as VGPU10/11 commands → vmvga `vgpu10/11` → DXVK D3D11. With `vgpu=9`
  (no DX caps) the driver should fall back to D3D11 feature level 9_x over
  its D3D9 DDI, as it does on VMware hardware version < 12. Not tested on
  vmvga.
- **D3D9 games** go through the D3D9 UMD `vm3dum.dll`. Whether the 9.17
  D3D9 UMD still emits legacy SVGA3D (VGPU9) commands on a DX-capable device,
  which would take our patched `vgpu9.c` → DXVK D3D9 path, or something else
  is the main thing to check in the first boot (`VMVGA_DEBUG=on` shows the
  command families).

Open risk: our D3D9 fixes (patches 0001–0010) were all found with driver
7.14 on Windows 7. Driver 9.17 may send different command sequences. kroese says in issue #566 that 8.17/9.17 were the drivers he developed
and tested with, so the upstream path is exercised with them, but Halo Online on 8.17 crashed
before its title screen on Windows 7 (guest-setup.md), so expect new bugs.

What the Win7 setup can't carry over unchanged: **the shim**.
- `install.ps1` only shims entries that start with `vm3d*`; on Windows 10+
  the entry is a full DriverStore path, so it would skip it.
- `umdshim.c` (`target_path`) only loads a plain file name from the system
  directory; the real UMD now lives in
  `C:\Windows\System32\DriverStore\FileRepository\vm3d.inf_amd64_*\`. It
  needs to accept a path under that directory, and nowhere else.
- The Windows 8+ D3D9 runtime calls `pfnCreateResource2` when a UMD has it;
  the shim only hooks `CreateResource`, so its resource fix-ups could be
  bypassed. Hook both.
- Format list (`GetCaps`) changes should carry over.

## Plan

1. **ISO.** The owner downloads Windows 11 x64 English (United States) from
   https://www.microsoft.com/software-download/windows11 in a browser (the
   automated Fido-style request is refused, see VGPU.md) or pastes the link;
   check its SHA-256 against the list on that page.
2. **Firmware and TPM.** Add a UEFI mode to `scripts/vm.sh` (libvirt
   session supports both): `<os firmware='efi'>` with
   `OVMF_CODE.secboot.4m.fd` + a per-VM copy of `OVMF_VARS.4m.fd`,
   `<features><smm state='on'/>`, and
   `<tpm model='tpm-crb'><backend type='emulator' version='2.0'/></tpm>`
   (libvirt runs `/usr/sbin/swtpm` as the user, state under
   `~/.config/libvirt/swtpm`; to keep everything in the workspace, run QEMU
   directly with our own `swtpm socket` instead, as in the test above).
   Note: UNIX socket paths must stay under 108 bytes.
   - Arch's `OVMF_VARS.4m.fd` has no keys enrolled: Secure Boot is
     *capable* but off, which Windows 11 Setup accepts. To turn it on,
     enroll Microsoft's keys into the VM's vars copy with `virt-fw-vars`
     (`pip install virt-firmware` into `~/claude-workspace/work/venv`),
     including the 2023 CAs: the 2011 Microsoft CAs expired in June/October
     2026, and new boot media is signed by "Windows UEFI CA 2023".
3. **Install.** 64 GB qcow2 in `~/claude-workspace/vms/` (not in git),
   8 GB RAM, 4 vCPUs, `vgpu=11`, no NIC (local account; with an
   `autounattend.xml` no Microsoft account screen). SATA disk works with
   Windows' in-box drivers.
4. **Driver.** Extract `VmVideo.cab` from VMware Tools 13.1.5
   (`packages.vmware.com/tools/releases/13.1.5/windows/`): `7z x` the ISO's
   `setup.exe`, `cabextract VmVideo.cab`, keep the `*_Win10.<GUID>` files,
   strip the leading `_` and the `_Win10.<GUID>` suffix, rename `_debug` /
   `_stats` to `-debug` / `-stats` as the INF names them. In the guest:
   `pnputil /add-driver vm3d.inf /install`, reboot. The Tools installer
   refuses non-VMware hypervisors, so don't use it.
5. **First tests, in order:** DWM/desktop with vgpu=11 → dxdiag (feature
   levels, DDI version) → a D3D9 test (dxdiag's D3D9 test or Halo Online) →
   a D3D11 sample. Repeat the desktop with vgpu=9 to see whether the 9_x
   fallback works. Capture `VMVGA_DEBUG=on` logs for each.
6. **Shim port** (above), then Halo Online as the D3D9 regression test.
7. Disable sleep as on Windows 7 (S3 resume crash still unfixed).
   Windows 11 new installs turn on Memory Integrity (HVCI); the VMware
   driver is WHQL-signed, but check Device Manager if 3D is missing.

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
