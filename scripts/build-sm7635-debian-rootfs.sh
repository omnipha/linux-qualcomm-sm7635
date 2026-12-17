#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Build a repeatable Debian 13 (trixie) arm64 + Omnipha stack (keel, deck,
# rudder) rootfs tarball for Nothing Phone (3a) Pro (mb003 / SM7635).
#
# Adapts the mmdebstrap + omnipha-debs pattern from mb011
# (linux-samsung-s21-exynos2100/p3s-rescue/scripts/build-rootfs.sh) and
# Documentation/realme-gt2pro/gt2pro-rootfs-sync (linux-qualcomm-sm8450)
# without installing upstream phosh, phoc, squeekboard, or stevia packages.

set -euo pipefail
umask 0022
export PATH="/usr/sbin:/sbin:/usr/bin:/bin:${PATH}"

SCRIPT_DIR="$(cd -- "$(dirname -- "$0")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd)"

SUITE="${SM7635_DEBIAN_SUITE:-trixie}"
MIRROR="${SM7635_DEBIAN_MIRROR:-http://deb.debian.org/debian}"
HOSTNAME_VAL="${SM7635_HOSTNAME:-mb003}"
TIMEZONE_VAL="${SM7635_TIMEZONE:-Europe/Berlin}"
OMNIPHA_USER="${SM7635_USER:-omnipha}"
DEBS_DIR="${SM7635_OMNIPHA_DEBS_DIR:-/home/gregor/phone-second-life-data/mb011/build/omnipha-debs-v16}"
BUILD_DIR="${SM7635_ROOTFS_BUILD_DIR:-/mnt/sd512/relocated/home_gregor_sm7635-build}"
OUT_TAR="${SM7635_ROOTFS_TAR:-${BUILD_DIR}/mb003-debian-trixie-omnipha.tar.gz}"
LOG="${BUILD_DIR}/mb003-debian-trixie-omnipha.log"
AUTHKEYS_SRC="${SM7635_AUTHKEYS:-}"

die() {
	echo "ERROR: $*" >&2
	exit 1
}

resolve_authkeys() {
	if [ -n "${AUTHKEYS_SRC}" ] && [ -s "${AUTHKEYS_SRC}" ]; then
		return 0
	fi
	for cand in "${HOME}/.ssh/authorized_keys" "${HOME}/.ssh/id_ed25519.pub"; do
		if [ -s "${cand}" ]; then
			AUTHKEYS_SRC="${cand}"
			return 0
		fi
	done
	die "no SSH public key file found in ~/.ssh/"
}

check_host_tools() {
	for cmd in mmdebstrap dpkg-deb chroot tar sha256sum python3; do
		command -v "${cmd}" >/dev/null 2>&1 || die "missing host command: ${cmd}"
	done
	sudo -n true 2>/dev/null || die "passwordless sudo (sudo -n) is required for mmdebstrap chroot"
	[ -d "${DEBS_DIR}" ] || die "Omnipha deb directory not found: ${DEBS_DIR}"
}

collect_omnipha_debs() {
	OMNIPHA_DEBS=()
	for pkg in keel rudder rudder-common deck deck-common deck-mobile-tweaks deck-plugins; do
		local match
		match="$(find "${DEBS_DIR}" -maxdepth 1 -type f -name "${pkg}_*.deb" ! -name '*-dbgsym_*.deb' | sort -V | tail -n1 || true)"
		[ -n "${match}" ] && [ -r "${match}" ] || die "missing .deb for '${pkg}' in ${DEBS_DIR}"
		OMNIPHA_DEBS+=("${match}")
	done
}

STAGE_ROOT=""
cleanup() {
	set +e
	if [ -n "${STAGE_ROOT}" ] && [ -d "${STAGE_ROOT}" ]; then
		sudo -n umount -R "${STAGE_ROOT}/dev" >/dev/null 2>&1 || true
		sudo -n umount "${STAGE_ROOT}/sys" >/dev/null 2>&1 || true
		sudo -n umount "${STAGE_ROOT}/proc" >/dev/null 2>&1 || true
		sudo -n rm -rf "${STAGE_ROOT}" >/dev/null 2>&1 || true
	fi
}
trap cleanup EXIT

configure_base_system() {
	local root="$1"

	echo "${HOSTNAME_VAL}" | sudo -n tee "${root}/etc/hostname" >/dev/null
	if [ -e "${root}/usr/share/zoneinfo/${TIMEZONE_VAL}" ]; then
		sudo -n ln -sf "/usr/share/zoneinfo/${TIMEZONE_VAL}" "${root}/etc/localtime"
		echo "${TIMEZONE_VAL}" | sudo -n tee "${root}/etc/timezone" >/dev/null
	fi
	sudo -n tee "${root}/etc/hosts" >/dev/null <<EOF
127.0.0.1	localhost
127.0.1.1	${HOSTNAME_VAL}
::1		localhost ip6-localhost ip6-loopback
EOF
	sudo -n tee "${root}/etc/fstab" >/dev/null <<'EOF'
/dev/sda13	/	ext4	errors=remount-ro,noatime	0	0
EOF
	if [ ! -s "${root}/etc/machine-id" ]; then
		tr -d '-' </proc/sys/kernel/random/uuid | sudo -n tee "${root}/etc/machine-id" >/dev/null
		sudo -n chmod 0444 "${root}/etc/machine-id"
	fi

	# Enable Debian trixie-backports for Mesa >= 26.0 (Adreno 810 / 0x44010000 freedreno)
	# and configure hardware GLES2 rendering in keel/deck.
	sudo -n mkdir -p "${root}/etc/apt/sources.list.d" "${root}/etc/environment.d"
	sudo -n tee "${root}/etc/apt/sources.list.d/trixie-backports.list" >/dev/null <<'EOF'
deb http://deb.debian.org/debian trixie-backports main non-free-firmware
EOF
	sudo -n tee "${root}/etc/environment" >/dev/null <<'EOF'
WLR_RENDERER=gles2
EOF
	sudo -n tee "${root}/etc/environment.d/90-sm7635-gpu.conf" >/dev/null <<'EOF'
WLR_RENDERER=gles2
EOF

	if ! sudo -n chroot "${root}" id -u "${OMNIPHA_USER}" >/dev/null 2>&1; then
		sudo -n chroot "${root}" useradd -m -u 1000 -s /bin/bash \
			-G sudo,video,input,render,audio,plugdev,dialout,netdev "${OMNIPHA_USER}" >>"${LOG}" 2>&1
	fi
	sudo -n chroot "${root}" passwd -d "${OMNIPHA_USER}" >>"${LOG}" 2>&1 || true
	sudo -n mkdir -p "${root}/etc/sudoers.d"
	echo "${OMNIPHA_USER} ALL=(ALL:ALL) NOPASSWD: ALL" | sudo -n tee "${root}/etc/sudoers.d/90-${OMNIPHA_USER}" >/dev/null
	sudo -n chmod 0440 "${root}/etc/sudoers.d/90-${OMNIPHA_USER}"

	# SSH keys + key-only sshd on port 22.
	sudo -n mkdir -p "${root}/root/.ssh" "${root}/home/${OMNIPHA_USER}/.ssh" "${root}/etc/ssh/sshd_config.d" "${root}/etc/systemd/system/ssh.service.d"
	sudo -n cp "${AUTHKEYS_SRC}" "${root}/root/.ssh/authorized_keys"
	sudo -n cp "${AUTHKEYS_SRC}" "${root}/home/${OMNIPHA_USER}/.ssh/authorized_keys"
	sudo -n chmod 0700 "${root}/root/.ssh" "${root}/home/${OMNIPHA_USER}/.ssh"
	sudo -n chmod 0600 "${root}/root/.ssh/authorized_keys" "${root}/home/${OMNIPHA_USER}/.ssh/authorized_keys"
	sudo -n chown -R 0:0 "${root}/root/.ssh"
	sudo -n chown -R 1000:1000 "${root}/home/${OMNIPHA_USER}/.ssh"

	sudo -n tee "${root}/etc/ssh/sshd_config.d/99-sm7635-keyonly.conf" >/dev/null <<'EOF'
ListenAddress 0.0.0.0
PermitRootLogin prohibit-password
PasswordAuthentication no
KbdInteractiveAuthentication no
PubkeyAuthentication yes
EOF
	sudo -n tee "${root}/etc/systemd/system/ssh.service.d/10-runtime-dir.conf" >/dev/null <<'EOF'
[Service]
ExecStartPre=/bin/mkdir -p -m 0755 /run/sshd
EOF
	sudo -n ln -sf /usr/lib/systemd/system/ssh.service "${root}/etc/systemd/system/multi-user.target.wants/ssh.service" || true
	sudo -n ln -sf /dev/null "${root}/etc/systemd/system/systemd-firstboot.service"
}

install_omnipha_stack() {
	local root="$1"
	local restore_resolv=0

	sudo -n rm -rf "${root}/tmp/omnipha-debs"
	sudo -n mkdir -p "${root}/tmp/omnipha-debs"
	sudo -n cp "${OMNIPHA_DEBS[@]}" "${root}/tmp/omnipha-debs/"
	sudo -n chmod 0644 "${root}/tmp/omnipha-debs"/*.deb

	if [ ! -s "${root}/etc/resolv.conf" ] && [ -r /etc/resolv.conf ]; then
		sudo -n cp -L /etc/resolv.conf "${root}/etc/resolv.conf"
		restore_resolv=1
	fi

	sudo -n mount -t proc proc "${root}/proc"
	sudo -n mount -t sysfs sys "${root}/sys"
	sudo -n mount --bind /dev "${root}/dev"

	sudo -n chroot "${root}" apt-get update >>"${LOG}" 2>&1
	sudo -n chroot "${root}" /bin/sh -c \
		'DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends /tmp/omnipha-debs/*.deb' >>"${LOG}" 2>&1
	sudo -n chroot "${root}" /bin/sh -c \
		'DEBIAN_FRONTEND=noninteractive apt-get install -y -t trixie-backports libgl1-mesa-dri libegl-mesa0 libgbm1 libglx-mesa0 mesa-libgallium' >>"${LOG}" 2>&1
	sudo -n chroot "${root}" /bin/sh -c \
		'DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends rmtfs qrtr-tools libqmi-utils gpsd' >>"${LOG}" 2>&1
	sudo -n chroot "${root}" apt-get clean >>"${LOG}" 2>&1 || true

	sudo -n umount -R "${root}/dev"
	sudo -n umount "${root}/sys"
	sudo -n umount "${root}/proc"
	if [ "${restore_resolv}" -eq 1 ]; then
		sudo -n rm -f "${root}/etc/resolv.conf"
	fi
	sudo -n rm -rf "${root}/tmp/omnipha-debs"
}

configure_omnipha_session() {
	local root="$1"

	sudo -n mkdir -p "${root}/etc/deck" "${root}/etc/dconf/profile" "${root}/etc/dconf/db/local.d" \
		"${root}/etc/systemd/system/deck.service.d" "${root}/etc/systemd/user/deck.service.d" \
		"${root}/etc/systemd/sleep.conf.d" "${root}/etc/systemd/logind.conf.d" \
		"${root}/var/lib/systemd/linger"

	# Nothing Phone (3a) Pro panel: 1080x2392 DSI-1.
	sudo -n tee "${root}/etc/deck/keel.ini" >/dev/null <<'EOF'
[core]
xwayland = false

[output:DSI-1]
scale = 2
EOF

	sudo -n tee "${root}/etc/dconf/profile/user" >/dev/null <<'EOF'
user-db:user
system-db:local
EOF
	sudo -n tee "${root}/etc/dconf/db/local.d/00-sm7635-unlocked" >/dev/null <<'EOF'
[org/gnome/desktop/screensaver]
lock-enabled=false
lock-delay=uint32 0
idle-activation-enabled=false

[org/gnome/desktop/session]
idle-delay=uint32 300

[org/gnome/desktop/lockdown]
disable-lock-screen=true

[sm/puri/phosh/lockscreen]
require-unlock=false

[org/gnome/desktop/a11y/applications]
screen-keyboard-enabled=true

[org/gnome/settings-daemon/plugins/power]
idle-dim=false
power-button-action='nothing'
sleep-inactive-ac-type='nothing'
sleep-inactive-ac-timeout=0
sleep-inactive-battery-type='nothing'
sleep-inactive-battery-timeout=0
EOF
	sudo -n chroot "${root}" dconf update >>"${LOG}" 2>&1

	sudo -n mkdir -p "${root}/etc/udev/rules.d"
	sudo -n tee "${root}/etc/udev/rules.d/82-sm7635-accel-mount.rules" >/dev/null <<'EOF'
# Nothing Phone (3a) Pro: SSC accelerometer is mounted rotated 180 degrees (z stays)
SUBSYSTEM=="misc", KERNEL=="fastrpc-adsp*", ENV{ACCEL_MOUNT_MATRIX}="-1, 0, 0; 0, -1, 0; 0, 0, 1"
EOF
	sudo -n tee "${root}/etc/udev/rules.d/83-sm7635-dma-heap.rules" >/dev/null <<'EOF'
# Allow unprivileged camera/media users in the video group (libcamera SoftISP) to open /dev/dma_heap/system
SUBSYSTEM=="dma_heap", KERNEL=="system", GROUP="video", MODE="0660"
EOF

	sudo -n tee "${root}/etc/systemd/logind.conf.d/10-sm7635-ignore-power.conf" >/dev/null <<'EOF'
[Login]
HandlePowerKey=ignore
HandlePowerKeyLongPress=ignore
HandleSuspendKey=ignore
IdleAction=ignore
EOF
	sudo -n tee "${root}/etc/systemd/sleep.conf.d/10-sm7635-no-suspend.conf" >/dev/null <<'EOF'
[Sleep]
AllowSuspend=no
AllowHibernation=no
AllowSuspendThenHibernate=no
AllowHybridSleep=no
EOF
	sudo -n chroot "${root}" systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target >>"${LOG}" 2>&1 || true

	sudo -n tee "${root}/etc/systemd/system/deck.service.d/10-sm7635-gpu.conf" >/dev/null <<'EOF'
[Unit]
After=systemd-user-sessions.service sm7635-early-setup.service
Requires=user-runtime-dir@1000.service
After=user-runtime-dir@1000.service

[Service]
Environment=WLR_RENDERER=gles2
EOF
	sudo -n touch "${root}/var/lib/systemd/linger/${OMNIPHA_USER}"
	sudo -n chroot "${root}" systemctl disable getty@tty1.service >>"${LOG}" 2>&1 || true
	sudo -n rm -f "${root}/etc/systemd/system/getty.target.wants/getty@tty1.service"
	sudo -n ln -sf /usr/lib/systemd/system/deck.service "${root}/etc/systemd/system/graphical.target.wants/deck.service"
}

configure_sm7635_services() {
	local root="$1"

	sudo -n mkdir -p "${root}/usr/local/sbin" "${root}/etc/NetworkManager/conf.d" \
		"${root}/etc/systemd/journald.conf.d" "${root}/etc/systemd/network" \
		"${root}/etc/udev/rules.d" "${root}/var/log/journal" \
		"${root}/lib/firmware/qcom/milos"
	if command -v alsatplg >/dev/null 2>&1 && [ -f "${REPO_ROOT}/Documentation/nothing-asteroids-pro/nothing-asteroids-pro-tplg.conf" ]; then
		alsatplg -c "${REPO_ROOT}/Documentation/nothing-asteroids-pro/nothing-asteroids-pro-tplg.conf" \
			-o "/tmp/nothing-asteroids-pro-tplg.$$.bin" >>"${LOG}" 2>&1
		sudo -n install -m 0644 "/tmp/nothing-asteroids-pro-tplg.$$.bin" \
			"${root}/lib/firmware/qcom/milos/nothing-asteroids-pro-tplg.bin"
		rm -f "/tmp/nothing-asteroids-pro-tplg.$$.bin"
	fi
	sudo -n tee "${root}/etc/systemd/network/10-usb0-gadget.link" >/dev/null <<'EOF'
[Match]
OriginalName=usb0

[Link]
NamePolicy=keep kernel
EOF
	sudo -n tee "${root}/etc/systemd/network/10-sm7635-wlan.link" >/dev/null <<'EOF'
[Match]
OriginalName=wlan0

[Link]
NamePolicy=keep kernel
EOF
	sudo -n tee "${root}/etc/udev/rules.d/80-sm7635-wlan-mac.rules" >/dev/null <<'EOF'
ACTION=="add", SUBSYSTEM=="net", KERNEL=="wlan*", ATTR{address}=="00:00:00:00:00:00", RUN+="/bin/sh -c 'h=$(cksum </etc/machine-id | cut -d\" \" -f1); ip link set dev %k address $(printf 02:76:35:%02x:%02x:%02x $(((h>>16)&255)) $(((h>>8)&255)) $((h&255)))'"
EOF
	sudo -n tee "${root}/etc/NetworkManager/conf.d/20-wifi-mac.conf" >/dev/null <<'EOF'
[device]
wifi.scan-rand-mac-address=no

[connection]
wifi.cloned-mac-address=preserve
EOF
	sudo -n cp "${REPO_ROOT}/Documentation/nothing-asteroids-pro/gadget-setup.sh" "${root}/usr/local/sbin/sm7635-gadget-setup.sh"
	sudo -n cp "${REPO_ROOT}/Documentation/nothing-asteroids-pro/reboot-fastboot" "${root}/usr/local/sbin/sm7635-reboot-bootloader"
	sudo -n cp "${REPO_ROOT}/scripts/sm7635-gnss.py" "${root}/usr/local/sbin/sm7635-gnss"
	sudo -n chmod 0755 "${root}/usr/local/sbin/sm7635-gadget-setup.sh" "${root}/usr/local/sbin/sm7635-reboot-bootloader" "${root}/usr/local/sbin/sm7635-gnss"

	sudo -n tee "${root}/usr/local/sbin/sm7635-early-setup" >/dev/null <<'EOF'
#!/bin/sh
set -eu
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

mkdir -p /run/sshd /run/user/1000 /var/lib/tqftpserv /var/run/wpa_supplicant
chmod 0755 /run/sshd
chown 1000:1000 /run/user/1000

if [ -x /sbin/gadget-setup.sh ]; then
	/sbin/gadget-setup.sh >/run/gadget-setup.log 2>&1 || true
elif [ -x /usr/local/sbin/sm7635-gadget-setup.sh ]; then
	/usr/local/sbin/sm7635-gadget-setup.sh >/run/gadget-setup.log 2>&1 || true
fi

if [ -d /sys/class/net/usb0 ]; then
	ip addr replace 172.16.42.2/24 dev usb0 2>/dev/null || true
	ip link set usb0 up 2>/dev/null || true
fi

[ -w /sys/class/graphics/fb0/blank ] && echo 0 >/sys/class/graphics/fb0/blank 2>/dev/null || true
if [ -d "/lib/modules/$(uname -r)" ] && [ ! -f "/lib/modules/$(uname -r)/modules.dep" ] && command -v depmod >/dev/null 2>&1; then
	depmod -a >/run/depmod.log 2>&1 || true
fi

if ! mountpoint -q /vendor/firmware_mnt 2>/dev/null; then
	i=0
	while [ "$i" -lt 32 ] && [ ! -b /dev/sde35 ] && [ ! -b /dev/sde6 ]; do
		sleep 0.25
		i=$((i + 1))
	done
	FW_PART=""
	[ -b /dev/sde35 ] && FW_PART=/dev/sde35
	[ -z "$FW_PART" ] && [ -b /dev/sde6 ] && FW_PART=/dev/sde6
	if [ -n "$FW_PART" ]; then
		mkdir -p /vendor/firmware_mnt /lib/firmware/ath11k/WCN6750/hw1.0 /readonly/vendor
		mount -t vfat -o ro "$FW_PART" /vendor/firmware_mnt 2>/dev/null || true
	fi
fi
if [ -d /vendor/firmware_mnt/image ]; then
	mkdir -p /lib/firmware/ath11k/WCN6750/hw1.0 /readonly/vendor
	ln -sfn /vendor/firmware_mnt/image/qca6750 /lib/firmware/qca6750
	ln -sfn /vendor/firmware_mnt/image/qca6750/bdwlan.elf /lib/firmware/ath11k/WCN6750/hw1.0/board.bin
	ln -sfn /vendor/firmware_mnt/image/qca6750/regdb.bin /lib/firmware/ath11k/WCN6750/hw1.0/regdb.bin
	for j in /vendor/firmware_mnt/image/*.jsn /vendor/firmware_mnt/image/adsp* /vendor/firmware_mnt/image/cdsp* /vendor/firmware_mnt/image/ipa_fws.* /vendor/firmware_mnt/image/modem.*; do
		[ -e "$j" ] && ln -sfn "$j" "/lib/firmware/${j##*/}"
	done
	[ -d /vendor/firmware_mnt/image/modem_pr ] && ln -sfn /vendor/firmware_mnt/image/modem_pr /lib/firmware/modem_pr
	ln -sfn /vendor/firmware_mnt /readonly/vendor/firmware_mnt
	ln -sfn /vendor/firmware_mnt /readonly/firmware
fi

if ! mountpoint -q /vendor/bt_firmware 2>/dev/null; then
	BT_PART=""
	for cand in /dev/disk/by-partlabel/bluetooth_b /dev/disk/by-partlabel/bluetooth_a /dev/sde36 /dev/sde7; do
		if [ -b "$cand" ]; then
			BT_PART="$cand"
			break
		fi
	done
	if [ -n "$BT_PART" ]; then
		mkdir -p /vendor/bt_firmware /lib/firmware/qca /readonly/vendor
		mount -t vfat -o ro "$BT_PART" /vendor/bt_firmware 2>/dev/null || true
	fi
fi
if [ -d /vendor/bt_firmware/image ]; then
	mkdir -p /lib/firmware/qca /readonly/vendor
	for btf in /vendor/bt_firmware/image/*; do
		[ -e "$btf" ] && ln -sfn "$btf" "/lib/firmware/qca/${btf##*/}"
	done
	ln -sfn /vendor/bt_firmware /readonly/vendor/bt_firmware
fi

if { [ ! -s /lib/firmware/tfa98xx.cnt ] || [ ! -s /lib/firmware/qcom/vpu/vpu20_p2_gen2_s7.mbn ]; } && [ -b /dev/sda6 ]; then
	modprobe erofs 2>/dev/null || true
	mkdir -p /tmp/.vendor_a_ro
	if mount -o ro,loop,offset=5678039040,sizelimit=1269284864 /dev/sda6 /tmp/.vendor_a_ro 2>/dev/null; then
		[ -s /tmp/.vendor_a_ro/firmware/tfa98xx.cnt ] && install -m 0644 /tmp/.vendor_a_ro/firmware/tfa98xx.cnt /lib/firmware/tfa98xx.cnt
		if [ -s /tmp/.vendor_a_ro/firmware/vpu20_2v.mbn ]; then
			mkdir -p /lib/firmware/qcom/vpu
			install -m 0644 /tmp/.vendor_a_ro/firmware/vpu20_2v.mbn /lib/firmware/qcom/vpu/vpu20_p2_gen2_s7.mbn
		fi
		umount /tmp/.vendor_a_ro 2>/dev/null || true
	fi
	rmdir /tmp/.vendor_a_ro 2>/dev/null || true
fi

if [ -x /sbin/pd-mapper ] && ! pgrep -x pd-mapper >/dev/null 2>&1; then
	nohup /sbin/pd-mapper >/run/pd-mapper.log 2>&1 </dev/null &
fi
if [ -x /sbin/tqftpserv ] && ! pgrep -x tqftpserv >/dev/null 2>&1; then
	nohup /sbin/tqftpserv >/run/tqftpserv.log 2>&1 </dev/null &
fi
for m in qmi_helpers qcom_pil_info qcom_common qcom_sysmon qcom_q6v5 qcom_q6v5_pas rmtfs_mem ipa ath11k ath11k_ahb apr q6prm q6prm-clocks snd-q6apm q6apm-dai q6apm-lpass-dais snd-soc-tfa9873 snd-soc-sc8280xp; do
	if ! modprobe "${m}" 2>/dev/null && [ -r "/lib/modules/$(uname -r)/${m}.ko" ]; then
		insmod "/lib/modules/$(uname -r)/${m}.ko" 2>/dev/null || true
	fi
done
if [ -d /sys/bus/platform/devices/3f40000.ipa ] && [ ! -e /sys/bus/platform/devices/3f40000.ipa/driver ] && [ -w /sys/bus/platform/drivers/ipa/bind ]; then
	echo 3f40000.ipa >/sys/bus/platform/drivers/ipa/bind 2>/dev/null || true
fi

i=0
while [ "$i" -lt 10 ] && [ ! -e /dev/qcom_rmtfs_mem1 ]; do
	sleep 0.1
	i=$((i + 1))
done
if [ -x /usr/bin/rmtfs ] && [ -e /dev/qcom_rmtfs_mem1 ] && [ -e /lib/firmware/modem.mdt ]; then
	if [ ! -d /run/rmtfs ]; then
		mkdir -m 0700 -p /run/rmtfs
		for p in modemst1 modemst2 fsg fsc; do
			[ -b "/dev/disk/by-partlabel/${p}" ] && dd if="/dev/disk/by-partlabel/${p}" of="/run/rmtfs/${p}" bs=1M status=none 2>/dev/null || true
		done
		ln -sfn modemst1 /run/rmtfs/modem_fs1
		ln -sfn modemst2 /run/rmtfs/modem_fs2
		ln -sfn fsc      /run/rmtfs/modem_fsc
		ln -sfn fsg      /run/rmtfs/modem_fsg
	fi
	for rp in /sys/class/remoteproc/remoteproc*; do
		if [ "$(cat "${rp}/name" 2>/dev/null || true)" = "modem" ] && [ "$(cat "${rp}/state" 2>/dev/null || true)" = "offline" ]; then
			echo start > "${rp}/state" 2>/dev/null || true
			i=0
			while [ "$i" -lt 20 ] && [ "$(cat "${rp}/state" 2>/dev/null || true)" != "running" ]; do
				sleep 0.2
				i=$((i + 1))
			done
			sleep 1
			break
		fi
	done
	if ! pgrep -x rmtfs >/dev/null 2>&1; then
		nohup /usr/bin/rmtfs -r -o /run/rmtfs >/run/rmtfs.log 2>&1 </dev/null &
	fi
fi

if [ -d /vendor/bt_firmware/image ]; then
	if [ -d /sys/class/bluetooth/hci0 ] && dmesg | grep -q 'Direct firmware load for qca/msbtfw.*failed'; then
		modprobe -r hci_uart 2>/dev/null || true
		sleep 0.2
		modprobe hci_uart 2>/dev/null || true
	elif [ ! -d /sys/class/bluetooth/hci0 ]; then
		modprobe hci_uart 2>/dev/null || true
	fi
	i=0
	while [ "$i" -lt 32 ] && ! dmesg | grep -q 'QCA setup on UART is completed'; do
		sleep 0.25
		i=$((i + 1))
	done
fi
if [ -d /sys/class/bluetooth/hci0 ] && command -v btmgmt >/dev/null 2>&1; then
	if hciconfig hci0 2>/dev/null | grep -q '00:00:00:00:5A:AD'; then
		h=$(cksum </etc/machine-id 2>/dev/null | cut -d" " -f1)
		[ -n "$h" ] || h=16468426
		bt_mac=$(printf '02:76:35:%02x:%02x:%02x' $(((h >> 16) & 255)) $(((h >> 8) & 255)) $(((h & 255) ^ 1)))
		i=0
		while [ "$i" -lt 10 ]; do
			if (sleep 0.5) | timeout 3 btmgmt --index 0 public-addr "$bt_mac" >/dev/null 2>&1; then
				break
			fi
			sleep 0.25
			i=$((i + 1))
		done
	fi
fi

if command -v amixer >/dev/null 2>&1; then
	i=0
	while [ "$i" -lt 32 ] && [ ! -e /proc/asound/card0 ]; do
		sleep 0.25
		i=$((i + 1))
	done
	if [ -e /proc/asound/card0 ]; then
		amixer -c 0 cset name="PRIMARY_MI2S_RX Audio Mixer MultiMedia1" 1 >/dev/null 2>&1 || true
		amixer -c 0 sset "stream0.vol_ctrl0 MultiMedia1 Playback Volu" 8192 >/dev/null 2>&1 || true
	fi
fi

if [ -d /sys/class/net/wlan0 ]; then
	cur_mac=$(cat /sys/class/net/wlan0/address 2>/dev/null || echo "")
	if [ -z "$cur_mac" ] || [ "$cur_mac" = "00:00:00:00:00:00" ]; then
		ser=$(tr -dc '0-9' </sys/devices/soc0/serial_number 2>/dev/null || echo 763503)
		n=$((ser & 0xffffffff))
		mac=$(printf '02:00:%02x:%02x:%02x:%02x' $(((n >> 24) & 255)) $(((n >> 16) & 255)) $(((n >> 8) & 255)) $((n & 255)))
		ip link set dev wlan0 address "$mac" 2>/dev/null || true
	fi
	ip link set dev wlan0 up 2>/dev/null || true
	command -v iw >/dev/null 2>&1 && iw dev wlan0 set power_save off 2>/dev/null || true
fi
EOF
	sudo -n chmod 0755 "${root}/usr/local/sbin/sm7635-early-setup"

	sudo -n tee "${root}/usr/local/sbin/sm7635-watchdog" >/dev/null <<'EOF'
#!/bin/sh
set -u
export PATH=/usr/local/sbin:/usr/local/bin:/sbin:/bin:/usr/sbin:/usr/bin

timeout_s=600
if [ -r /proc/cmdline ]; then
	for arg in $(cat /proc/cmdline); do
		case "$arg" in
			sm7635_watchdog=*) timeout_s="${arg#sm7635_watchdog=}" ;;
		esac
	done
fi
case "$timeout_s" in
	''|*[!0-9]*|0) exit 0 ;;
esac

sleep "$timeout_s"
if [ -e /run/keep ] || [ -e /tmp/keep ]; then
	exit 0
fi

logger -t sm7635-watchdog "watchdog expired (${timeout_s}s) without /run/keep; returning to fastboot" 2>/dev/null || true
if [ -x /sbin/reboot-bootloader ]; then
	exec /sbin/reboot-bootloader 2
fi
exec /usr/local/sbin/sm7635-reboot-bootloader 2
EOF
	sudo -n chmod 0755 "${root}/usr/local/sbin/sm7635-watchdog"

	sudo -n tee "${root}/etc/systemd/system/sm7635-early-setup.service" >/dev/null <<'EOF'
[Unit]
Description=SM7635 early USB gadget and device setup
After=local-fs.target systemd-udev-trigger.service
Before=NetworkManager.service wpa_supplicant.service bluetooth.service

[Service]
Type=oneshot
RemainAfterExit=yes
KillMode=process
TimeoutStartSec=30
ExecStart=/usr/local/sbin/sm7635-early-setup

[Install]
WantedBy=multi-user.target
EOF

	sudo -n tee "${root}/etc/systemd/system/sm7635-watchdog.service" >/dev/null <<'EOF'
[Unit]
Description=SM7635 autonomous fastboot return watchdog until /run/keep exists
DefaultDependencies=no
After=local-fs.target

[Service]
Type=simple
ExecStart=/usr/local/sbin/sm7635-watchdog

[Install]
WantedBy=sysinit.target
EOF

	sudo -n tee "${root}/etc/systemd/system/sm7635-gnss.service" >/dev/null <<'EOF'
[Unit]
Description=SM7635 MPSS QMI LOC GNSS NMEA bridge
After=sm7635-early-setup.service
Requires=sm7635-early-setup.service
Before=gpsd.service

[Service]
Type=notify
ExecStart=/usr/local/sbin/sm7635-gnss --pty /run/sm7635-gnss.pty
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF

	sudo -n tee "${root}/etc/default/gpsd" >/dev/null <<'EOF'
# Managed for SM7635 MPSS QMI LOC bridge (sm7635-gnss.service)
DEVICES="/run/sm7635-gnss.pty"
GPSD_OPTIONS="-n"
USBAUTO="false"
EOF

	sudo -n mkdir -p "${root}/etc/systemd/system/gpsd.service.d"
	sudo -n tee "${root}/etc/systemd/system/gpsd.service.d/sm7635.conf" >/dev/null <<'EOF'
[Unit]
After=sm7635-gnss.service
Requires=sm7635-gnss.service
EOF

	sudo -n mkdir -p "${root}/etc/systemd/system/sysinit.target.wants" "${root}/etc/systemd/system/multi-user.target.wants"
	sudo -n ln -sf /etc/systemd/system/sm7635-early-setup.service "${root}/etc/systemd/system/multi-user.target.wants/sm7635-early-setup.service"
	sudo -n ln -sf /etc/systemd/system/sm7635-gnss.service "${root}/etc/systemd/system/multi-user.target.wants/sm7635-gnss.service"
	sudo -n ln -sf /lib/systemd/system/gpsd.service "${root}/etc/systemd/system/multi-user.target.wants/gpsd.service"
	sudo -n ln -sf /etc/systemd/system/sm7635-watchdog.service "${root}/etc/systemd/system/sysinit.target.wants/sm7635-watchdog.service"
	sudo -n rm -f "${root}/etc/systemd/system/multi-user.target.wants/qrtr-ns.service" "${root}/etc/systemd/system/multi-user.target.wants/rmtfs.service"
	sudo -n ln -sf /dev/null "${root}/etc/systemd/system/rmtfs.service"

	sudo -n tee "${root}/etc/NetworkManager/conf.d/10-unmanaged-usb.conf" >/dev/null <<'EOF'
[keyfile]
unmanaged-devices=interface-name:usb*;interface-name:ncm*;interface-name:rndis*;interface-name:enx*
EOF
	sudo -n tee "${root}/etc/systemd/journald.conf.d/99-sm7635-persistent.conf" >/dev/null <<'EOF'
[Journal]
Storage=persistent
Compress=yes
SystemMaxUse=128M
EOF
}

verify_rootfs_contract() {
	local root="$1"
	local pkg_list="${BUILD_DIR}/mb003-debian-trixie-omnipha.packages.txt"

	sudo -n chroot "${root}" dpkg-query -W -f='${Package}\t${Version}\n' | sort >"${pkg_list}"
	for forbidden in phosh phoc squeekboard phosh-osk-stevia; do
		if grep -q "^${forbidden}	" "${pkg_list}"; then
			die "forbidden upstream package installed: ${forbidden}"
		fi
	done
	for required in keel deck deck-common deck-mobile-tweaks deck-plugins rudder rudder-common openssh-server systemd kbd; do
		grep -q "^${required}	" "${pkg_list}" || die "required package missing: ${required}"
	done
	for bin in usr/bin/keel usr/bin/deck-session usr/libexec/deck usr/bin/rudder usr/bin/chvt sbin/init usr/lib/systemd/systemd; do
		sudo -n test -e "${root}/${bin}" || die "missing required path in rootfs: /${bin}"
	done
	sudo -n test -s "${root}/root/.ssh/authorized_keys" || die "missing /root/.ssh/authorized_keys"
}

main() {
	mkdir -p "${BUILD_DIR}"
	: >"${LOG}"
	resolve_authkeys
	check_host_tools
	collect_omnipha_debs

	STAGE_ROOT="$(sudo -n mktemp -d "${BUILD_DIR}/stage-debian.XXXXXX")"

	local pkgs=(
		systemd systemd-sysv udev dbus-broker dconf-cli
		sudo openssh-server ca-certificates curl nano less procps psmisc iproute2 e2fsprogs python3 libglib2.0-bin libcap2-bin kmod kbd
		gnome-session-bin gnome-settings-daemon librsvg2-common gnome-backgrounds
		libgstreamer1.0-0 libgstreamer-plugins-base1.0-0 gstreamer1.0-plugins-base gsettings-desktop-schemas mutter-common feedbackd
		gnome-console nautilus gnome-text-editor gnome-calculator
		libgl1-mesa-dri libegl-mesa0 libgles2 mesa-utils-bin libinput-bin libinput-tools evtest grim wlr-randr
		network-manager wpasupplicant iw wireless-regdb bluez rfkill systemd-timesyncd
		alsa-utils i2c-tools v4l-utils
		fonts-dejavu-core fonts-lato fonts-noto-core hunspell-en-us
	)
	local pkg_csv
	pkg_csv="$(IFS=,; echo "${pkgs[*]}")"

	echo "=== mmdebstrap ${SUITE} arm64 ===" | tee -a "${LOG}"
	sudo -n mmdebstrap --mode=sudo --architectures=arm64 --variant=minbase \
		--components="main,non-free-firmware" --include="${pkg_csv}" \
		"${SUITE}" "${STAGE_ROOT}" "${MIRROR}" >>"${LOG}" 2>&1

	echo "=== configure base system + install Omnipha .debs ===" | tee -a "${LOG}"
	configure_base_system "${STAGE_ROOT}"
	install_omnipha_stack "${STAGE_ROOT}"
	configure_omnipha_session "${STAGE_ROOT}"
	configure_sm7635_services "${STAGE_ROOT}"
	verify_rootfs_contract "${STAGE_ROOT}"

	echo "=== pack tarball ${OUT_TAR} ===" | tee -a "${LOG}"
	sudo -n tar --numeric-owner -czf "${OUT_TAR}" -C "${STAGE_ROOT}" .
	sudo -n chown "$(id -u):$(id -g)" "${OUT_TAR}"
	sha256sum "${OUT_TAR}" | tee "${OUT_TAR}.sha256"
}

main "$@"
