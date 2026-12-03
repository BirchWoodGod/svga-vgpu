#!/usr/bin/env bash
# Windows 11 VM with the vmvga 3D device: UEFI (OVMF Secure Boot build),
# TPM 2.0 (swtpm), no network card unless VM_NET=user, headless; drive it with scripts/qmp.py
# (screenshots, keys). QEMU is run directly, not through libvirt, so
# everything stays in VM_DIR. See docs/windows11.md.
#
#   scripts/win11-vm.sh driver TOOLS_ISO   extract the SVGA driver from a VMware Tools ISO
#   scripts/win11-vm.sh setup-iso          build VM_DIR/setup.iso (autounattend + driver + test runner)
#   scripts/win11-vm.sh job DIR            build VM_DIR/job-<name>.iso from DIR (job.ps1 + files)
#   W11_ISO=Win11.iso scripts/win11-vm.sh install   create the disk and install unattended
#   scripts/win11-vm.sh start [vgpu] [qemu args...]  boot (vgpu 9, 10 or 11; default 11)
#
# Environment:
#   VM_DIR      VM files (default ./vm/win11; UNIX socket paths must stay < 108 bytes)
#   BUILD_DIR   where scripts/build.sh put QEMU (default ./build)
#   SETUP_ISO   CD in the second drive (default VM_DIR/setup.iso); the guest's test
#               runner executes \svga\job\job.ps1 from any CD once per \svga\job\id.txt
#   VM_RAM_GIB  guest RAM (default 8); VM_DISK_GIB (default 80)
#   VMVGA_DEBUG on|off; VMVGA_GUESTINFO "key=value;..." (patch 0012);
#   VMVGA_CAP2_EXTRA (patch 0013), VMVGA_DEVCAP_OVERRIDE (patch 0014), VMVGA_HP_QUEUE (0017).
#   VM_GPU      vmvga (default) or std (recovery boot without the SVGA device)
#   VM_NET      none (default: no network card) or user: an e1000e card on QEMU's
#               user-mode network (slirp: NAT, outgoing only, no host ports forwarded;
#               note the guest can still reach host services on 10.0.2.2)
#   VM_CACHE_DIR  Mesa/DXVK shader caches (default VM_DIR/cache; never ~/.cache)
#   VM_DISPLAY  QEMU -display backend (default none: headless; gtk for a window)
#   WIN11_D3D11=1  opt-in preset for D3D10/11 with VMware's 9.17 driver (WDDM 1.3,
#               feature level 11_0; see docs/windows11.md). DXVK logs go to VM_DIR,
#               but vmvga silences them unless VMVGA_DEBUG=on.
#   WIN11_WDDM2=1  the same as WDDM 2.0 (DDI 11.3) via the HP command queue (patch 0017,
#               VMVGA_HP_QUEUE=1 + guestinfo svga.wddm.enableHPQueue=TRUE).
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD_DIR=${BUILD_DIR:-$ROOT/build}
P=$BUILD_DIR/prefix
V=${VM_DIR:-$ROOT/vm/win11}
OVMF_CODE=${OVMF_CODE:-/usr/share/edk2/x64/OVMF_CODE.secboot.4m.fd}
OVMF_VARS=${OVMF_VARS:-/usr/share/edk2/x64/OVMF_VARS.4m.fd}
mkdir -p "$V"

driver() { # Tools ISO -> $V/setup/svga/vm3d (Win10+ variant of VmVideo.cab)
	local iso=${1:?usage: win11-vm.sh driver VMware-tools-windows-*.iso} t
	t=$(mktemp -d "$V/.tools.XXXXXX")
	7z x -y -o"$t/iso" "$iso" setup.exe >/dev/null
	7z x -y -o"$t/msi" "$t/iso/setup.exe" VmVideo.cab >/dev/null
	cabextract -q -d "$t/cab" "$t/msi/VmVideo.cab"
	mkdir -p "$V/setup/svga/vm3d"
	local f n
	for f in "$t"/cab/*_Win10.*; do
		n=${f##*/}
		n=${n#_}
		n=${n%_Win10.*}
		# the INF names the variants -debug/-stats/-release
		n=$(sed -E 's/_(debug|stats|release)\./-\1./' <<<"$n")
		cp "$f" "$V/setup/svga/vm3d/$n"
	done
	grep -a -m1 "^DriverVer" <(iconv -f utf-16 -t utf-8 "$V/setup/svga/vm3d/vm3d.inf" 2>/dev/null || cat "$V/setup/svga/vm3d/vm3d.inf")
	echo "extracted $(ls "$V/setup/svga/vm3d" | wc -l) files; temp dir $t can be deleted"
}

setup_iso() {
	[[ -f $V/setup/svga/vm3d/vm3d.inf ]] || { echo "error: run 'win11-vm.sh driver TOOLS_ISO' first" >&2; exit 1; }
	cp "$ROOT/guest/win11/autounattend.xml" "$V/setup/"
	cp "$ROOT/guest/win11/firstlogon.cmd" "$ROOT/guest/win11/runner.ps1" "$V/setup/svga/"
	# first job: install the driver with pnputil, log, reboot
	mkdir -p "$V/setup/svga/job"
	echo 001-driver >"$V/setup/svga/job/id.txt"
	cp "$ROOT/guest/win11/driver-job.ps1" "$V/setup/svga/job/job.ps1"
	xorriso -as mkisofs -quiet -J -R -V SVGASETUP -o "$V/setup.iso" "$V/setup"
	echo "$V/setup.iso"
}

job() { # DIR with job.ps1 (+ files) -> job ISO; id = directory name
	local d=${1:?usage: win11-vm.sh job DIR} name s
	name=$(basename "$d")
	s=$(mktemp -d "$V/.job.XXXXXX")
	mkdir -p "$s/svga/job"
	cp -r "$d"/. "$s/svga/job/"
	echo "$name" >"$s/svga/job/id.txt"
	xorriso -as mkisofs -quiet -J -R -V SVGAJOB -o "$V/job-$name.iso" "$s"
	echo "$V/job-$name.iso (temp dir $s can be deleted)"
}

run() { # [vgpu] [extra qemu args...]
	local vgpu=${1:-11}
	if [[ ${WIN11_D3D11:-0} == 1 || ${WIN11_WDDM2:-0} == 1 ]]; then
		# Experimental, claims host support vmvga/DXVK may lack (docs/windows11.md):
		# CAP2 VIDEO_BLT gates the driver's WDDM 1.3/2.0 path; six DXFMT devcaps at
		# VMware's values so the D3D10/11 UMD offers 10_0..11_0.
		export VMVGA_CAP2_EXTRA=${VMVGA_CAP2_EXTRA:-0x10000}
		export VMVGA_DEVCAP_OVERRIDE=${VMVGA_DEVCAP_OVERRIDE:-148=0xe1,149=0x1e3,150=0x1e3,151=0x1e3,198=0xe3,199=0xe3}
		if [[ ${WIN11_WDDM2:-0} == 1 ]]; then
			# WDDM 2.0: dxgkrnl wants FlipOnVSyncMmIo, which the driver reports only
			# with its HP queue (SVGA_CAP_HP_CMD_QUEUE, CB context 1: patch 0017).
			export VMVGA_HP_QUEUE=1
			export VMVGA_GUESTINFO="svga.wddm.enableHPQueue=TRUE${VMVGA_GUESTINFO:+;$VMVGA_GUESTINFO}"
		else
			export VMVGA_GUESTINFO="svga.wddm.enableWDDMv2_0=FALSE;svga.wddm.enableWDDMv1_3=TRUE${VMVGA_GUESTINFO:+;$VMVGA_GUESTINFO}"
		fi
	fi
	shift || true
	[[ -x $P/bin/qemu-system-x86_64 ]] || { echo "error: run scripts/build.sh first" >&2; exit 1; }
	[[ -f $V/disk.qcow2 ]] || { echo "error: no $V/disk.qcow2 (run install)" >&2; exit 1; }
	[[ -f $V/vars.fd ]] || cp "$OVMF_VARS" "$V/vars.fd"
	if [[ ! -f $V/xfer.img ]]; then # FAT32 "XFER" disk for getting logs out (mtools: -i xfer.img@@1M)
		truncate -s 1G "$V/xfer.img"
		echo 'start=2048, type=c' | sfdisk -q "$V/xfer.img"
		mformat -i "$V/xfer.img@@1M" -F -v XFER ::
	fi
	local nic gpu
	if [[ ${VM_GPU:-vmvga} == std ]]; then # recovery boot: plain VGA, the SVGA driver doesn't load
		gpu=(-vga std)
	else
		gpu=(-vga none -device "vmvga,3d=on,vgpu=$vgpu,vgamem_mb=128,surface_mb=${VMVGA_SURFACE_MB:-2048},debug=${VMVGA_DEBUG:-off},bus=pcie.0,addr=0x10")
	fi
	case ${VM_NET:-none} in
	none) nic=(-nic none) ;;
	user) nic=(-nic user,model=e1000e) ;; # Windows 11 has the e1000e driver inbox
	*) echo "error: VM_NET must be none or user" >&2; exit 1 ;;
	esac
	mkdir -p "$V/tpm"
	/usr/sbin/swtpm socket --tpm2 --tpmstate dir="$V/tpm" --ctrl type=unixio,path="$V/tpm.sock" \
		--terminate --daemon --pid file="$V/swtpm.pid" --log file="$V/swtpm.log"
	# Keep Mesa's and DXVK's shader caches in VM_DIR, not in ~/.cache.
	local cache=${VM_CACHE_DIR:-$V/cache}
	mkdir -p "$cache/mesa"
	exec env LD_LIBRARY_PATH="$P/lib" XDG_CACHE_HOME="$cache" MESA_SHADER_CACHE_DIR="$cache/mesa" \
		DXVK_STATE_CACHE_PATH="$cache" VMVGA_DUMP_DIR="$V/framedump" DXVK_LOG_PATH="${DXVK_LOG_PATH:-$V}" "$P/bin/qemu-system-x86_64" \
		-name svga-win11 -machine q35,smm=on,vmport=on,accel=kvm \
		-cpu host,hv_relaxed,hv_vapic,hv_spinlocks=0x1fff,hv_time -smp 4,cores=4 -m "${VM_RAM_GIB:-8}G" \
		-global driver=cfi.pflash01,property=secure,value=on \
		-drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
		-drive if=pflash,format=raw,file="$V/vars.fd" \
		-chardev socket,id=chrtpm,path="$V/tpm.sock" -tpmdev emulator,id=tpm0,chardev=chrtpm -device tpm-crb,tpmdev=tpm0 \
		-drive if=none,id=hd0,format=qcow2,discard=unmap,file="$V/disk.qcow2" -device ide-hd,drive=hd0,bus=ide.0,bootindex=1 \
		-drive if=none,id=cd1,media=cdrom,readonly=on,file="${SETUP_ISO:-$V/setup.iso}" -device ide-cd,drive=cd1,bus=ide.2,id=cdsetup \
		-drive if=none,id=xfer,format=raw,file="$V/xfer.img" -device qemu-xhci,id=xhci -device usb-storage,drive=xfer,bus=xhci.0 \
		-device usb-tablet,bus=xhci.0 \
		"${gpu[@]}" \
		-device ich9-intel-hda -device hda-duplex,audiodev=snd0 -audiodev none,id=snd0 \
		"${nic[@]}" -display "${VM_DISPLAY:-none}" -qmp unix:"$V/qmp.sock",server=on,wait=off "$@"
}

case ${1:-} in
driver) driver "${2:-}" ;;
setup-iso) setup_iso ;;
job) job "${2:-}" ;;
install)
	: "${W11_ISO:?set W11_ISO to the Windows 11 ISO}"
	[[ -f $V/setup.iso ]] || setup_iso
	[[ -f $V/disk.qcow2 ]] || qemu-img create -q -f qcow2 "$V/disk.qcow2" "${VM_DISK_GIB:-80}G"
	echo "Windows Setup asks to press a key to boot from CD: send one with"
	echo "  for i in \$(seq 20); do scripts/qmp.py key ret; sleep 0.5; done"
	run 11 -drive "if=none,id=cd0,media=cdrom,readonly=on,file=$(realpath "$W11_ISO")" \
		-device ide-cd,drive=cd0,bus=ide.1,id=cdwin,bootindex=2
	;;
start) shift; run "${1:-11}" "${@:2}" ;; # extra args after vgpu go to QEMU
*) sed -n '2,28p' "$0" >&2; exit 1 ;;
esac
