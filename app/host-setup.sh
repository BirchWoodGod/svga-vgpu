#!/bin/sh
# svga-vgpu: the one-time root step. Run as root (pkexec app/host-setup.sh, or sudo).
# The app shows this command; it never runs it by itself.
#
#  1. /etc/modprobe.d/svga-vgpu-kvm.conf: kvm.enable_vmware_backdoor=1 (the VMware
#     graphics driver in the guest talks to the host through VMware's I/O port).
#  2. If /dev/kvm isn't usable by everyone: add the calling user to the 'kvm' group.
#  3. Reload kvm if no VM is running, so 1. takes effect now; otherwise ask for a reboot.
#
# Nothing else: no packages, no services, no files outside /etc/modprobe.d.
set -eu

if [ "$(id -u)" != 0 ]; then
	echo "run as root: pkexec $0  (or sudo $0)" >&2
	exit 1
fi
user=${PKEXEC_UID:+$(id -nu "$PKEXEC_UID")}
user=${user:-${SUDO_USER:-}}

conf=/etc/modprobe.d/svga-vgpu-kvm.conf
if ! grep -qs 'enable_vmware_backdoor=1' "$conf" /etc/modprobe.d/*.conf; then
	echo "options kvm enable_vmware_backdoor=1" >"$conf"
	echo "wrote $conf"
fi

if [ -n "$user" ] && [ -e /dev/kvm ] && [ "$(stat -c %a /dev/kvm)" != 666 ]; then
	grp=$(stat -c %G /dev/kvm)
	if ! id -nG "$user" | tr ' ' '\n' | grep -qx "$grp"; then
		usermod -aG "$grp" "$user"
		echo "added $user to group $grp: log out and back in"
	fi
fi

if [ "$(cat /sys/module/kvm/parameters/enable_vmware_backdoor 2>/dev/null)" = Y ]; then
	echo "kvm.enable_vmware_backdoor is already on"
	exit 0
fi
if [ ! -e /sys/module/kvm/initstate ]; then
	echo "kvm is built into this kernel: add kvm.enable_vmware_backdoor=1 to the kernel command line and reboot"
	exit 0
fi
if pgrep -x 'qemu-system-.*' >/dev/null 2>&1 || [ -n "$(lsmod | awk '$1=="kvm"{print $3}' | grep -v '^[01]$')" ]; then
	echo "a VM is running: reboot to finish"
	exit 0
fi
vendor=kvm_amd
grep -q GenuineIntel /proc/cpuinfo && vendor=kvm_intel
if modprobe -r "$vendor" kvm 2>/dev/null && modprobe "$vendor"; then
	echo "kvm reloaded: enable_vmware_backdoor=$(cat /sys/module/kvm/parameters/enable_vmware_backdoor)"
else
	modprobe "$vendor" 2>/dev/null || true
	echo "couldn't reload kvm (in use?): reboot to finish"
fi
