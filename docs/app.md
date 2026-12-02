# Gaming VM app (design, v0)

A desktop app for people moving from Windows to Linux: it installs Windows 11
in a virtual machine with 3D graphics (QEMU vmvga → DXVK → Vulkan on the host
GPU) and starts it with one click. It's standalone and works on any distro first;
it ships in WagonOS (gaming bundle) later. The user brings their own Windows 11
ISO and licence.

Code: `app/` (backend library + CLI `app/svga-vm`, GTK UI `app/svga-vm-gui`),
guest files in `guest/app/`. Status of v0 is at the end.

## User flow

1. **First run: "Which games can work".** A notice, shown once before anything
   else (text below). The user acknowledges it ("I Understand"). It stays in the menu afterwards.
2. **This computer.** The host check (`svga-vm doctor`, menu *This Computer…*)
   lists KVM, the KVM VMware backdoor, QEMU, OVMF, swtpm, tools, Vulkan and RAM. Each
   failed item has the exact fix; fixes that need root are one command the user
   runs (`pkexec app/host-setup.sh`). The app itself never asks for root.
3. **New VM.** Name, Windows 11 ISO (file chooser; the dialog links to
   microsoft.com/software-download/windows11), edition (Pro/Home), optional
   product key, account name and optional password, auto sign-in, disk size
   (default 120 GB, thin), RAM (default 8 GB, max 75% of the host), CPU cores
   (default half the host's threads, up to 8), internet on/off. Optional: a VMware Tools
   ISO for the 3D driver, with the licence notice (below) and a switch the user has to turn on, plus
   "Direct3D 11 (experimental)".
4. **Unattended install.** *Create and Install* builds the VM folder, a setup
   ISO with a generated `autounattend.xml`, and starts the VM. The app presses
   Enter at OVMF's "Press any key to boot from CD" prompt over QMP. Windows Setup then runs without
   clicks (GPT, local account, no online-account screens, no network during
   setup, edition from Microsoft's generic install key unless the user gave
   theirs). At first logon `firstlogon.cmd` turns sleep off (QEMU crashes on S3
   resume with vmvga), installs the SVGA driver with `pnputil` if one was
   supplied, and writes `\svgaapp\installed.txt` to the VM's small USB disk
   labelled XFER. The app reads that marker (mtools) and flips the VM from
   *installing* to *installed*. About 25 minutes, measured with the test VM.
5. **Play.** *Play* starts the VM in a window (QEMU's GTK display) with
   internet (user-mode NAT), sound (PipeWire, falling back to PulseAudio or none)
   and the vmvga 3D device. *Shut Down* presses the ACPI power button. Windows
   shuts down cleanly. The CLI has `stop --force` and `kill` for a hung guest.

## Tech choice

- **UI: GTK 4 + libadwaita, in Python (PyGObject).**
  - It runs on every distro: GTK 4/libadwaita/PyGObject are packaged
    everywhere, and they are all in the GNOME Flatpak runtime, so a Flatpak needs
    no extra UI dependencies. It looks native on GNOME and reasonable on KDE (the
    WagonOS default can still decide this).
  - Python keeps the backend and UI in one language with no build step; the
    backend uses only the standard library.
  - Alternatives: Rust + gtk4-rs (same toolkit, safer for a bigger
    app, but slower to iterate; worth it once the UI settles), Qt/QML (better
    KDE fit, heavier to package), Electron/Tauri (rejected: a browser engine for five
    buttons).
- **Backend: a library + CLI** (`app/svgavm/`, `python3 -m svgavm`). The GUI calls
  the same functions in-process (in a worker thread). The CLI is the testable,
  scriptable surface and what WagonOS can call. It's a port of
  `scripts/win11-vm.sh` (same machine, devices and D3D11 preset). A test reads the script and fails
  when they drift. The script stays as the developer tool.
- **QEMU runs directly, not through libvirt.** That avoids a system daemon, polkit rules,
  and a `libvirt` group, and it works inside Flatpak. Each VM is one folder:
  `$XDG_DATA_HOME/svga-vgpu/vms/<name>/` with `vm.json` (mode 0600, it holds the
  Windows password), `disk.qcow2`, `vars.fd` (UEFI variables), `tpm/` (swtpm
  state), `setup.iso`, `xfer.img`, `cache/` (Mesa/DXVK shader caches: never
  `~/.cache`), `logs/`, and the sockets. The app talks to QEMU over QMP (`qmp.sock`).
  It starts QEMU detached (`setsid -f`), so closing the app doesn't kill the VM.
  It tracks QEMU by `-pidfile` and checks `/proc/PID/cmdline` against the VM folder.
- **Dry run everywhere.** Every side effect goes through an `Actions` object.
  `--dry-run` swaps in a recorder that prints each step, and most tests use it.

## Root steps, and how each is avoided or minimised

| Need | Root? | v0 handling |
|---|---|---|
| Patched QEMU (vmvga + DXVK-native) | No | User-space build in the app (`scripts/build.sh` → `build/prefix`, or bundled in the Flatpak/AppImage). Distro QEMU can't work: vmvga is out of tree. |
| `/dev/kvm` access | Sometimes | 0666 on systemd distros (Arch, Fedora, Manjaro). Debian/Ubuntu: 0660 `root:kvm` → `host-setup.sh` adds the user to the group (re-login). Flatpak: `--device=kvm`. |
| `kvm.enable_vmware_backdoor=1` | **Yes** | The VMware driver talks to the host through VMware's I/O port. The parameter is read-only at runtime. `host-setup.sh` writes `/etc/modprobe.d/svga-vgpu-kvm.conf` and reloads kvm if no VM runs; otherwise it asks for a reboot. Kernels with kvm built in need it on the kernel command line: the app explains how and never edits the boot loader. A native package (AUR/deb/rpm, WagonOS) can ship the modprobe file, which leaves only the reload or reboot. **This is the one root step that can't be avoided** with VMware's driver. Our own guest driver could use a PCI BAR instead and drop it. |
| TPM 2.0 (Windows 11 requirement) | No | `swtpm socket` as the user, state in the VM folder, `--terminate` with QEMU. |
| UEFI + Secure Boot capable firmware (OVMF) | No to use | Distro OVMF found automatically (Arch, Debian/Ubuntu, Fedora, openSUSE paths) or bundled. Installing the distro package needs root; the bundle avoids it. Keys aren't enrolled (Secure Boot capable, off), which Windows Setup accepts. |
| Networking | No | QEMU user-mode network (slirp NAT, e1000e, inbox driver). No bridge, no tap, no `CAP_NET_ADMIN`. Downside: no inbound connections (fine for clients; hosting a game server would need port forwards, later). |
| Host tools (swtpm, xorriso, mtools, sfdisk, 7z, cabextract) | To install | Distro packages (the host check lists the missing ones) or bundled. |
| Vulkan driver | Already there | The host's Mesa/NVIDIA driver; the Flatpak uses the GL extension. |

So with a bundle the user's root steps come down to `pkexec host-setup.sh`
once (plus a reboot or re-login when the module can't be reloaded or the group changed).

## Anti-cheat honesty screen

Shown on first run (GUI dialog, and by the CLI before the first `create`), and later from
the menu. Text in `app/svgavm/gui.py` (`ANTICHEAT_BODY`), based on
`DUMP/VM-ANTICHEAT-GAMES.md` in the workspace:

> Many online games with kernel-level anti-cheat refuse to run in any virtual
> machine: Valorant and League of Legends (Vanguard), Fortnite and many Easy
> Anti-Cheat games, Battlefield 6 and other EA games, Call of Duty, FACEIT,
> Rainbow Six, Destiny 2, and possibly GTA Online (BattlEye). It is decided per
> game and can change with any update.
>
> This app never hides that Windows runs in a virtual machine. Hiding it is
> anti-cheat evasion and can get your game account banned. If a game refuses the
> VM, that's the answer.
>
> Good fits: single-player and offline games, and online games without kernel
> anti-cheat (CS2 on Valve servers, Minecraft, ...), using Direct3D 9 to 11.
> Direct3D 12, and Vulkan or OpenGL inside Windows, don't work yet.

The policy: the VM always identifies as QEMU/KVM with a VMware SVGA adapter.
There are no CPUID, SMBIOS or ACPI tricks, no "stealth" option, and no help with
it in docs or support.

## The VMware SVGA driver: can't ship it, and probably can't be used this way

Checked 2026-12-02 against Broadcom's current Specific Program Documentation
(the licence terms for VMware products):

- *VMware Desktop Hypervisor Pro SPD, February 2026* and *VMware vSphere
  Foundation SPD, May 2026* both say: "VMware Tools is a suite of utilities and
  drivers that can be installed in a Guest Operating System to enhance the
  performance and functionality of a Guest Operating System when running in a
  Virtual Machine in conjunction with a VMware hypervisor. **Customer may not use
  VMware Tools with any other hypervisor.** Customer may distribute the VMware
  Tools to third parties solely when installed in a Guest Operating System within
  a Virtual Machine." The Desktop SPD also forbids modifying, reverse engineering or
  disassembling VMware Tools.
  Sources: <https://ftpdocs.broadcom.com/cadocs/0/VMware_Desktop_Hypervisor_Pro_SPD_February2026.pdf>,
  <https://ftpdocs.broadcom.com/cadocs/0/VVF_SPD_May2026.pdf>.
- Older notes in `docs/windows11.md` called use on another hypervisor a grey
  area. In the current terms it's **explicitly not allowed**. That clause binds the licensee (the person
  using VMware Tools), not this project's code, but an app built around it can't
  present it as OK.

Consequences:

- **The app never bundles, downloads or links a download of VMware Tools.** v0 doesn't
  offer a download button: the user can point it at a Tools ISO they already have,
  behind the notice in `vm.py` (`VMWARE_NOTICE`). The GUI needs the "I checked VMware's
  licence terms" switch, and the CLI needs `--accept-vmware-terms`. Without the driver
  Windows installs and runs with basic graphics (no 3D).
- For a public release this makes **our own guest driver** (own QEMU device +
  WDDM driver forwarding to DXVK/vkd3d-proton, already the owner's direction) the
  real path, not just a nicer one. It needs a Microsoft attestation-signed
  driver (EV certificate) to install on stock Windows 11.
- Our patches 0012–0015 and the D3D9 shim work around the driver's behaviour
  from outside. The shim sits in front of VMware's UMD in the guest. Whether that counts as
  "modifying" VMware Tools under the Desktop SPD is a question for a lawyer
  before any release that tells users to install the shim with VMware's driver.

Not legal advice. The owner should get a real opinion before a public release.

## Packaging (recommendation)

1. **Flatpak (Flathub) as the main any-distro package.** GNOME runtime (GTK 4,
   libadwaita, PyGObject included), `--device=kvm`, `--device=dri`,
   `--socket=pulseaudio`/PipeWire, `--filesystem=xdg-download:ro` or portal file
   chooser for ISOs. Bundle QEMU+vmvga+DXVK-native, swtpm (+libtpms), OVMF,
   xorriso, mtools as modules. The backdoor step can't be done from the sandbox,
   so the host check shows the one host command. `host-setup.sh` has to be reachable
   outside the sandbox: publish it, or let the app write it to the user's Downloads.
2. **AppImage** as the alternative single file (same contents; host needs FUSE).
3. **Native packages** (AUR first, later deb/rpm via OBS, and WagonOS) ship the
   modprobe file themselves, which drops the root step to a reboot.

## v0 status (2026-12-02, branch `app-v0`)

Works:
- `app/svga-vm doctor | list | create | start | stop | kill | status | show | import`,
  with `--dry-run` for create/import/start/stop. 59 tests (`python -m pytest app/tests
  --basetemp=<short dir>`): config validation, autounattend rendering (XML-parsed, escaping),
  QEMU argv vs `scripts/win11-vm.sh`, the host check on fake `/sys` trees, and the full
  create → start (install) → status → stop → marker → start (installed) → kill lifecycle against
  a fake QEMU that speaks QMP. Driver file naming is checked against the shell script's real output.
- Real `create` on this host: disk, vars, XFER disk and setup ISO; with a VMware Tools ISO
  it extracts the same 31 driver files as `win11-vm.sh driver`.
- The GTK app runs: first-run notice, VM list with status and Play/Shut Down, the new-VM
  dialog, and the host check (tested under Xvfb).

Not done yet (next):
- A real end-to-end unattended install through the app (the generated
  `autounattend.xml` differs from the tested one only in its template values).
- Snapshot/restore ("undo the last change") and delete (both deliberately left out of v0),
  disk resize, a settings page, progress during install (screenshots via QMP), USB
  gamepad passthrough, shared folder, display scaling/full screen.
- The D3D9 shim isn't installed by the app. Its install depends on the VMware licence question above.
- Flatpak manifest, `.desktop` file and icon.
