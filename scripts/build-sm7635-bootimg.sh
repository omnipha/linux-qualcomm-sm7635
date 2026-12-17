#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Reproducible kernel, DTB, initramfs, and Android boot image builder for
# Nothing Phone (3a) Pro (A059P, SM7635 / Milos, unit mb003).
#
# Produces in DIST_DIR (default: <OUT_DIR>/dist):
#   - boot.img             (Android header v4: gzipped Image.gz + cmdline)
#   - boot-signed-tail.img (optional 100 MiB boot.img preserving stock AVB tail)
#   - init_boot.img        (Android header v4: BusyBox + Dropbear initramfs)
#   - vendor_boot-dtb-swap.img (optional 100 MiB stock vendor_boot with Pro DTB + AVB tail)
#   - vendor_boot-hybrid.img   (optional 100 MiB stock vendor_boot patching Volcano DTB #9 in-place + AVB tail)
#   - dtbo-empty.img         (Empty DTBO table v0 for neutralizing dtbo_b)
#   - dtbo-noop.img          (1-entry matching no-op DTBO overlay)
#   - dtbo-swap-65.img       (optional 24 MiB stock dtbo_b with entry 65 swapped to no-op + AVB tail)
#   - boot-standalone.img (Android header v2: Image.gz + initramfs + Pro DTB for fastboot boot)
#   - dtbo-empty.img      (Empty DTBO table v0 for neutralizing dtbo_b)
#   - SHA256SUMS          (Reproducible SHA-256 manifest)

set -euo pipefail
umask 022

ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
WORK=${WORK:-$HOME/sm7635-build}
OUT_DIR=${OUT_DIR:-$ROOT/out}
DIST_DIR=${DIST_DIR:-}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 8)}

BUSYBOX_DEB=${BUSYBOX_DEB:-$WORK/busybox-static_1.37.0-7ubuntu1_arm64.deb}
BUSYBOX_URL="https://ports.ubuntu.com/ubuntu-ports/pool/main/b/busybox/busybox-static_1.37.0-7ubuntu1_arm64.deb"
BUSYBOX_SHA256="fcf50794faf920455895d7ef103d1c54b9ebf7f18d2e52982dbf3903b7769592"

DROPBEAR_TARBALL=${DROPBEAR_TARBALL:-$WORK/dropbear-2026.94.tar.bz2}
DROPBEAR_URL="https://matt.ucc.asn.au/dropbear/releases/dropbear-2026.94.tar.bz2"
DROPBEAR_SHA256="e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81"

PD_MAPPER_BIN=${PD_MAPPER_BIN:-/mnt/sd512/relocated/home_gregor_sm7635-build/out/pd-mapper}
PD_MAPPER_SHA256="40acf0b06856205cb6cb9d53084afe5f6619fd1330c13242be1464b1dede3f43"
TQFTPSERV_BIN=${TQFTPSERV_BIN:-/mnt/sd512/relocated/home_gregor_sm7635-build/out/tqftpserv}
TQFTPSERV_SHA256="4eacb4ae30fe9c1ee3078bf140bd391c0179c2e8599461c67636d26006313965"
WLAN_BUNDLE_TAR=${WLAN_BUNDLE_TAR:-/mnt/sd512/relocated/home_gregor_sm7635-build/wlan-tools/wlan-bundle-arm64.tar.gz}
WLAN_BUNDLE_SHA256="4acd05936bc7a785610da54b0f026263acfb4f04fce88e4ef5c3c60c385ad93d"

PUBKEY=${PUBKEY:-}
if [ -z "$PUBKEY" ]; then
	if [ -f "$HOME/.ssh/id_ed25519.pub" ]; then
		PUBKEY="$HOME/.ssh/id_ed25519.pub"
	else
		PUBKEY="$HOME/.ssh/id_rsa.pub"
	fi
fi

DEFAULT_CMDLINE="earlycon=tty0 console=ttyGS0 console=tty0 ignore_loglevel loglevel=8 printk.time=1 clk_ignore_unused pd_ignore_unused consoleblank=0 oops=panic panic=5 nvmem_reboot_mode.early_boot_guard=1 gunyah_wdt.early_timeout=30 sm7635_watchdog=600 panic_on_no_udc=1"
CMDLINE=${CMDLINE:-$DEFAULT_CMDLINE}
VENDOR_CMDLINE=${VENDOR_CMDLINE:-"$DEFAULT_CMDLINE bootconfig"}

# Stock A059P offsets from ~/phone-second-life-data/mb003/parts/{boot,init_boot,vendor_boot}_a.img
BOOT_PAGE_SIZE=4096
BOOT_BASE="0x00000000"
BOOT_KERNEL_OFFSET="0x00008000"
BOOT_RAMDISK_OFFSET="0x01000000"
BOOT_TAGS_OFFSET="0x00000100"
BOOT_DTB_OFFSET="0x01f00000"

CLEAN_BUILD=0
SKIP_KERNEL=0
STOCK_BOOT=${STOCK_BOOT:-}
STOCK_VENDOR_BOOT=${STOCK_VENDOR_BOOT:-}
STOCK_DTBO=${STOCK_DTBO:-}
NO_STOCK_TAIL=0

if [ -z "$STOCK_BOOT" ]; then
	for cand in \
		"$HOME/phone-second-life-data/mb003/parts/boot_b.img" \
		"$HOME/phone-second-life-data/mb003/parts/boot_a.img" \
		"$HOME/github_repos/phone-second-life/devices/mb003/boot/stock-2026-10-19/boot_b.img.xz"; do
		if [ -f "$cand" ]; then
			STOCK_BOOT="$cand"
			break
		fi
	done
fi

if [ -z "$STOCK_VENDOR_BOOT" ]; then
	for cand in \
		"$HOME/phone-second-life-data/mb003/parts/vendor_boot_b.img" \
		"$HOME/phone-second-life-data/mb003/parts/vendor_boot_a.img" \
		"$HOME/github_repos/phone-second-life/devices/mb003/boot/stock-2026-10-19/vendor_boot_b.img.xz"; do
		if [ -f "$cand" ]; then
			STOCK_VENDOR_BOOT="$cand"
			break
		fi
	done
fi

if [ -z "$STOCK_DTBO" ]; then
	for cand in \
		"$HOME/phone-second-life-data/mb003/parts/dtbo_b.img" \
		"$HOME/phone-second-life-data/mb003/parts/dtbo_a.img" \
		"$HOME/github_repos/phone-second-life/devices/mb003/boot/stock-2026-10-19/dtbo_b.img.xz"; do
		if [ -f "$cand" ]; then
			STOCK_DTBO="$cand"
			break
		fi
	done
fi

usage() {
	cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Options:
  --clean                Remove OUT_DIR before building
  --skip-kernel          Skip kernel/DTB build (repackage existing OUT_DIR outputs)
  --out-dir PATH         Kbuild O= directory (default: $ROOT/out)
  --dist-dir PATH        Artifact directory (default: <out-dir>/dist)
  --pubkey PATH          SSH public key to bake (default: ~/.ssh/id_ed25519.pub)
  --busybox-deb PATH     busybox-static arm64 .deb (default: $BUSYBOX_DEB)
  --dropbear-tar PATH    dropbear source tarball (default: $DROPBEAR_TARBALL)
  --stock-boot PATH        Stock boot_a/b image (.img or .img.xz) for signed-tail boot-signed-tail.img
  --stock-vendor-boot PATH Stock vendor_boot_a/b image (.img or .img.xz) for vendor_boot-dtb-swap.img
  --stock-dtbo PATH        Stock dtbo_a/b image (.img or .img.xz) for dtbo-swap-65.img
  --no-stock-tail          Do not generate signed-tail stock-envelope images
  -j, --jobs N           Parallel build jobs (default: $JOBS)
  -h, --help             Show this help
EOF
}

while [ "$#" -gt 0 ]; do
	case "$1" in
		--clean) CLEAN_BUILD=1; shift ;;
		--skip-kernel) SKIP_KERNEL=1; shift ;;
		--out-dir) OUT_DIR="$2"; shift 2 ;;
		--dist-dir) DIST_DIR="$2"; shift 2 ;;
		--pubkey) PUBKEY="$2"; shift 2 ;;
		--busybox-deb) BUSYBOX_DEB="$2"; shift 2 ;;
		--dropbear-tar) DROPBEAR_TARBALL="$2"; shift 2 ;;
		--stock-boot) STOCK_BOOT="$2"; shift 2 ;;
		--stock-vendor-boot) STOCK_VENDOR_BOOT="$2"; shift 2 ;;
		--stock-dtbo) STOCK_DTBO="$2"; shift 2 ;;
		--no-stock-tail) NO_STOCK_TAIL=1; shift ;;
		-j|--jobs) JOBS="$2"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) echo "error: unknown option: $1" >&2; usage >&2; exit 1 ;;
	esac
done

[ -n "$DIST_DIR" ] || DIST_DIR="$OUT_DIR/dist"

die() { printf 'error: %s\n' "$*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "missing required host tool: $1"; }

if ! command -v clang >/dev/null 2>&1 && [ -x /usr/lib/llvm-17/bin/clang ]; then
	PATH="/usr/lib/llvm-17/bin:$PATH"
	export PATH
fi

for tool in make clang ld.lld llvm-objcopy mkbootimg unpack_bootimg python3 cpio lz4 sha256sum dpkg-deb curl file fakeroot dtc tar aarch64-linux-gnu-gcc; do
	need "$tool"
done

# Pin reproducibility environment
export LC_ALL=C
export TZ=UTC0
export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1797072000}
export KBUILD_BUILD_TIMESTAMP=${KBUILD_BUILD_TIMESTAMP:-"$(date -u -d "@$SOURCE_DATE_EPOCH" '+%a %b %d %H:%M:%S UTC %Y')"}
export KBUILD_BUILD_VERSION=${KBUILD_BUILD_VERSION:-1}
export KBUILD_BUILD_USER=${KBUILD_BUILD_USER:-omnipha}
export KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-sm7635}

if [ "$CLEAN_BUILD" -eq 1 ]; then
	rm -rf "$OUT_DIR"
fi

DTB_PRO="$OUT_DIR/arch/arm64/boot/dts/qcom/milos-nothing-asteroids-pro.dtb"
DTB_AST="$OUT_DIR/arch/arm64/boot/dts/qcom/milos-nothing-asteroids.dtb"
DTB_FP6="$OUT_DIR/arch/arm64/boot/dts/qcom/milos-fairphone-fp6.dtb"
KERNEL_IMAGE_GZ="$OUT_DIR/arch/arm64/boot/Image.gz"

if [ "$SKIP_KERNEL" -eq 0 ]; then
	mkdir -p "$OUT_DIR"
	if [ ! -f "$OUT_DIR/.config" ] || [ "$ROOT/arch/arm64/configs/omnipha_sm7635_defconfig" -nt "$OUT_DIR/.config" ]; then
		make -C "$ROOT" O="$OUT_DIR" ARCH=arm64 LLVM=1 omnipha_sm7635_defconfig
	fi
	make -C "$ROOT" -j "$JOBS" O="$OUT_DIR" ARCH=arm64 LLVM=1 \
		Image.gz modules qcom/milos-nothing-asteroids-pro.dtb \
		qcom/milos-nothing-asteroids.dtb qcom/milos-fairphone-fp6.dtb
fi

[ -s "$KERNEL_IMAGE_GZ" ] || die "missing built kernel: $KERNEL_IMAGE_GZ"
[ -s "$DTB_PRO" ] || die "missing built DTB: $DTB_PRO"
[ -s "$DTB_AST" ] || die "missing built DTB: $DTB_AST"
[ -s "$DTB_FP6" ] || die "missing built DTB: $DTB_FP6"
[ -f "$OUT_DIR/.config" ] || die "missing kernel config: $OUT_DIR/.config"

for opt in CONFIG_USB_GADGET CONFIG_CONFIGFS_FS CONFIG_USB_CONFIGFS \
	CONFIG_USB_CONFIGFS_ACM CONFIG_USB_F_ACM CONFIG_U_SERIAL_CONSOLE \
	CONFIG_USB_CONFIGFS_NCM CONFIG_USB_F_NCM \
	CONFIG_USB_CONFIGFS_ECM CONFIG_USB_F_ECM \
	CONFIG_USB_DWC3 CONFIG_USB_DWC3_QCOM \
	CONFIG_PHY_SNPS_EUSB2 CONFIG_PHY_QCOM_EUSB2_REPEATER \
	CONFIG_DRM_SIMPLEDRM CONFIG_DRM_MSM CONFIG_DRM_FBDEV_EMULATION \
	CONFIG_SM_DISPCC_MILOS \
	CONFIG_BACKLIGHT_CLASS_DEVICE CONFIG_DRM_PANEL_RAYDIUM_RM69220 \
	CONFIG_VT CONFIG_VT_CONSOLE CONFIG_FRAMEBUFFER_CONSOLE \
	CONFIG_FONT_TER16x32 CONFIG_PSTORE CONFIG_PSTORE_RAM \
	CONFIG_PSTORE_CONSOLE CONFIG_NVMEM_REBOOT_MODE \
	CONFIG_NVMEM_SPMI_SDAM CONFIG_GUNYAH_WATCHDOG CONFIG_WATCHDOG_SYSFS CONFIG_DEVTMPFS CONFIG_DEVTMPFS_MOUNT \
	CONFIG_SCSI_UFS_QCOM CONFIG_PHY_QCOM_QMP_UFS CONFIG_SM_TCSRCC_8650 \
	CONFIG_MAILBOX CONFIG_QCOM_IPCC CONFIG_QCOM_AOSS_QMP CONFIG_QCOM_SMP2P \
	CONFIG_RPMSG_QCOM_GLINK_SMEM CONFIG_QRTR CONFIG_QRTR_SMD \
	CONFIG_CFG80211 CONFIG_MAC80211 \
	CONFIG_RD_LZ4; do
	grep -qx "${opt}=y" "$OUT_DIR/.config" || die "kernel .config missing ${opt}=y"
done

# Validate host SSH public key (never committed to git)
[ -s "$PUBKEY" ] || die "missing SSH public key: $PUBKEY (pass --pubkey PATH)"
python3 - "$PUBKEY" <<'PY'
import base64
import pathlib
import sys

line = pathlib.Path(sys.argv[1]).read_text().strip()
fields = line.split()
if len(fields) < 2 or fields[0] not in ("ssh-ed25519", "ssh-rsa"):
    raise SystemExit(f"unsupported SSH public key type in {sys.argv[1]}")
raw = base64.b64decode(fields[1], validate=True)
if fields[0] == "ssh-ed25519" and (not raw.startswith(b"\x00\x00\x00\x0bssh-ed25519\x00\x00\x00\x20") or len(raw) != 51):
    raise SystemExit("invalid ssh-ed25519 key payload")
PY

mkdir -p "$WORK" "$OUT_DIR/tools" "$DIST_DIR"

# Fetch & verify busybox-static arm64
if [ ! -f "$BUSYBOX_DEB" ]; then
	echo "Downloading busybox-static arm64..."
	curl -fL --retry 3 --retry-delay 2 -o "$BUSYBOX_DEB" "$BUSYBOX_URL"
fi
printf '%s  %s\n' "$BUSYBOX_SHA256" "$BUSYBOX_DEB" | sha256sum -c -

# Build / cache static arm64 Dropbear
DROPBEAR_CACHED="$WORK/dropbear-2026.94-aarch64-static"
DROPBEAR_LICENSE_CACHED="$WORK/dropbear-2026.94-LICENSE"
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/sm7635-stage.XXXXXXXX")
trap 'rm -rf "$STAGE"' EXIT

if [ ! -x "$DROPBEAR_CACHED" ] || [ ! -f "$DROPBEAR_LICENSE_CACHED" ]; then
	if [ ! -f "$DROPBEAR_TARBALL" ]; then
		echo "Downloading dropbear 2026.94..."
		curl -fL --retry 3 --retry-delay 2 -o "$DROPBEAR_TARBALL" "$DROPBEAR_URL"
	fi
	printf '%s  %s\n' "$DROPBEAR_SHA256" "$DROPBEAR_TARBALL" | sha256sum -c -

	echo "Building static arm64 Dropbear..."
	mkdir -p "$STAGE/db"
	(
		cd "$STAGE/db"
		tar -xjf "$DROPBEAR_TARBALL" --strip-components=1
		cat >localoptions.h <<'OPTIONS'
#define DROPBEAR_SVR_PASSWORD_AUTH 0
#define DROPBEAR_SVR_PAM_AUTH 0
#define DROPBEAR_SVR_LOCALTCPFWD 0
#define DROPBEAR_SVR_REMOTETCPFWD 0
#define DROPBEAR_DSS 0
#define DO_MOTD 0
OPTIONS
		CC=aarch64-linux-gnu-gcc ./configure --host=aarch64-linux-gnu \
			--enable-static --disable-zlib --disable-syslog \
			--disable-lastlog --disable-wtmp --disable-utmp \
			--disable-pututline --disable-pututxline >/dev/null
		make -j "$JOBS" PROGRAMS=dropbear >/dev/null
	)
	install -m 0755 "$STAGE/db/dropbear" "$DROPBEAR_CACHED"
	install -m 0644 "$STAGE/db/LICENSE" "$DROPBEAR_LICENSE_CACHED"
fi

file "$DROPBEAR_CACHED" | grep -q 'ARM aarch64' || die "dropbear binary is not aarch64"
file "$DROPBEAR_CACHED" | grep -qE 'statically linked|static-pie linked' || die "dropbear binary is not static"
if command -v qemu-aarch64 >/dev/null 2>&1; then
	qemu-aarch64 "$DROPBEAR_CACHED" -V 2>&1 | grep -q 'v2026.94' || die "dropbear qemu smoke test failed"
fi

# Build static arm64 restart2 helper
RESTART2_SRC="$ROOT/scripts/sm7635-restart2.c"
[ -f "$RESTART2_SRC" ] || die "missing $RESTART2_SRC"
aarch64-linux-gnu-gcc -nostdlib -static -O2 -Wall -Wextra "$RESTART2_SRC" -o "$STAGE/restart2"
file "$STAGE/restart2" | grep -q 'ARM aarch64' || die "restart2 is not aarch64"
file "$STAGE/restart2" | grep -q 'statically linked' || die "restart2 is not static"

# Assemble initramfs root
INITRAMFS_SRC="$ROOT/Documentation/nothing-asteroids-pro/initramfs-init"
GADGET_SRC="$ROOT/Documentation/nothing-asteroids-pro/gadget-setup.sh"
REBOOT_FB_SRC="$ROOT/Documentation/nothing-asteroids-pro/reboot-fastboot"
UDHCPC_SRC="$ROOT/Documentation/nothing-asteroids-pro/udhcpc-script"
ROOTFS_INIT_SRC="$ROOT/Documentation/nothing-asteroids-pro/rootfs-init"
for f in "$INITRAMFS_SRC" "$GADGET_SRC" "$REBOOT_FB_SRC" "$UDHCPC_SRC" "$ROOTFS_INIT_SRC"; do
	[ -f "$f" ] || die "missing source file: $f"
done

IROOT="$STAGE/initramfs_root"
mkdir -p "$STAGE/pkg" "$IROOT/bin" "$IROOT/sbin" "$IROOT/lib" "$IROOT/dev/pts" \
	"$IROOT/proc" "$IROOT/sys/kernel/config" "$IROOT/sys/fs/pstore" \
	"$IROOT/run" "$IROOT/etc" "$IROOT/root/.ssh" "$IROOT/tmp" \
	"$IROOT/var/run" "$IROOT/usr/share/doc/dropbear"
chmod 0755 "$IROOT" "$IROOT/bin" "$IROOT/sbin" "$IROOT/lib" "$IROOT/dev" "$IROOT/dev/pts" \
	"$IROOT/proc" "$IROOT/sys" "$IROOT/sys/kernel" "$IROOT/sys/kernel/config" \
	"$IROOT/sys/fs" "$IROOT/sys/fs/pstore" "$IROOT/run" "$IROOT/etc" \
	"$IROOT/var" "$IROOT/var/run" "$IROOT/usr" "$IROOT/usr/share" \
	"$IROOT/usr/share/doc" "$IROOT/usr/share/doc/dropbear"
chmod 0700 "$IROOT/root" "$IROOT/root/.ssh"
chmod 1777 "$IROOT/tmp"

dpkg-deb -x "$BUSYBOX_DEB" "$STAGE/pkg"
BB="$STAGE/pkg/usr/bin/busybox"
[ -f "$BB" ] || die "busybox binary missing in $BUSYBOX_DEB"
file "$BB" | grep -q 'ARM aarch64' || die "busybox is not aarch64"
file "$BB" | grep -q 'statically linked' || die "busybox is not static"
install -m 0755 "$BB" "$IROOT/bin/busybox"

for applet in sh ash ip ifconfig ping sleep mount umount mkdir mknod ln cp mv rm \
	ls cat echo printf grep awk sed tr wc head tail uname hostname dmesg ps \
	kill reboot poweroff sync touch chmod chown setsid cttyhack seq id env \
	insmod rmmod lsmod modprobe udhcpc basename dirname cut sort mktemp timeout \
	switch_root chroot mountpoint findfs \
	pwd find stat sha256sum dd df free uptime date clear reset stty getty login; do
	ln -sf busybox "$IROOT/bin/$applet"
done
ln -sf ../bin/busybox "$IROOT/sbin/init"

STAGE_MODS=""
if grep -qx "CONFIG_DRM_MSM=m" "$OUT_DIR/.config"; then
	STAGE_MODS="$STAGE_MODS \
		$OUT_DIR/drivers/gpu/drm/drm_exec.ko \
		$OUT_DIR/drivers/gpu/drm/drm_gpuvm.ko \
		$OUT_DIR/drivers/gpu/drm/scheduler/gpu-sched.ko \
		$OUT_DIR/drivers/soc/qcom/mdt_loader.ko \
		$OUT_DIR/drivers/soc/qcom/ubwc_config.ko \
		$OUT_DIR/drivers/gpu/drm/display/drm_dp_aux_bus.ko \
		$OUT_DIR/drivers/gpu/drm/msm/msm.ko"
fi
if grep -qx "CONFIG_QCOM_Q6V5_PAS=m" "$OUT_DIR/.config"; then
	STAGE_MODS="$STAGE_MODS \
		$OUT_DIR/drivers/soc/qcom/qmi_helpers.ko \
		$OUT_DIR/drivers/remoteproc/qcom_pil_info.ko \
		$OUT_DIR/drivers/remoteproc/qcom_common.ko \
		$OUT_DIR/drivers/remoteproc/qcom_sysmon.ko \
		$OUT_DIR/drivers/remoteproc/qcom_q6v5.ko \
		$OUT_DIR/drivers/remoteproc/qcom_q6v5_pas.ko"
fi
if grep -qx "CONFIG_ATH11K_AHB=m" "$OUT_DIR/.config"; then
	STAGE_MODS="$STAGE_MODS \
		$OUT_DIR/drivers/net/wireless/ath/ath11k/ath11k.ko \
		$OUT_DIR/drivers/net/wireless/ath/ath11k/ath11k_ahb.ko"
fi
if grep -qx "CONFIG_LEDS_AW200XX=m" "$OUT_DIR/.config"; then
	STAGE_MODS="$STAGE_MODS \
		$OUT_DIR/drivers/leds/leds-aw200xx.ko"
fi
if [ -n "$STAGE_MODS" ]; then
	mkdir -p "$IROOT/lib/modules"
	for ko in $STAGE_MODS; do
		[ -f "$ko" ] || die "missing built module: $ko"
		install -m 0644 "$ko" "$IROOT/lib/modules/$(basename "$ko")"
		if command -v llvm-strip >/dev/null 2>&1; then
			llvm-strip --strip-unneeded "$IROOT/lib/modules/$(basename "$ko")"
		fi
	done
fi

if [ -f "$PD_MAPPER_BIN" ]; then
	printf '%s  %s\n' "$PD_MAPPER_SHA256" "$PD_MAPPER_BIN" | sha256sum -c -
	install -m 0755 "$PD_MAPPER_BIN" "$IROOT/sbin/pd-mapper"
fi
if [ -f "$TQFTPSERV_BIN" ]; then
	printf '%s  %s\n' "$TQFTPSERV_SHA256" "$TQFTPSERV_BIN" | sha256sum -c -
	install -m 0755 "$TQFTPSERV_BIN" "$IROOT/sbin/tqftpserv"
fi
if [ -f "$WLAN_BUNDLE_TAR" ]; then
	printf '%s  %s\n' "$WLAN_BUNDLE_SHA256" "$WLAN_BUNDLE_TAR" | sha256sum -c -
	tar -xzf "$WLAN_BUNDLE_TAR" -C "$IROOT" --no-same-owner --exclude='*/.*' ./bin ./lib 2>/dev/null || \
		tar -xzf "$WLAN_BUNDLE_TAR" -C "$IROOT" --no-same-owner ./bin ./lib
	chmod 0755 "$IROOT/bin" "$IROOT/lib" "$IROOT/sbin"
fi

install -m 0755 "$DROPBEAR_CACHED" "$IROOT/bin/dropbear"
install -m 0644 "$DROPBEAR_LICENSE_CACHED" "$IROOT/usr/share/doc/dropbear/LICENSE"
install -m 0755 "$STAGE/restart2" "$IROOT/bin/restart2"
install -m 0755 "$INITRAMFS_SRC" "$IROOT/init"
install -m 0755 "$GADGET_SRC" "$IROOT/sbin/gadget-setup.sh"
install -m 0755 "$REBOOT_FB_SRC" "$IROOT/sbin/reboot-bootloader"
install -m 0755 "$UDHCPC_SRC" "$IROOT/sbin/udhcpc-script"
install -m 0755 "$ROOTFS_INIT_SRC" "$IROOT/sbin/omnipha-root-init"

install -m 0600 "$PUBKEY" "$IROOT/root/.ssh/authorized_keys"

build_cpio_lz4() {
	local src_dir="$1"
	local out_file="$2"
	local create_devs="$3"

	fakeroot -- sh -s "$src_dir" "$out_file" "$create_devs" "$SOURCE_DATE_EPOCH" <<'FAKEROOT_SH'
set -eu
src_dir="$1"
out_file="$2"
create_devs="$3"
epoch="$4"

if [ "$create_devs" = "1" ]; then
	mknod -m 0622 "$src_dir/dev/console" c 5 1
	mknod -m 0644 "$src_dir/dev/kmsg" c 1 11
	mknod -m 0666 "$src_dir/dev/null" c 1 3
	mknod -m 0666 "$src_dir/dev/zero" c 1 5
	mknod -m 0666 "$src_dir/dev/ptmx" c 5 2
	mknod -m 0666 "$src_dir/dev/tty" c 5 0
	mknod -m 0620 "$src_dir/dev/tty0" c 4 0
	mknod -m 0620 "$src_dir/dev/tty1" c 4 1
fi

find "$src_dir" -exec touch -h -d "@$epoch" {} +
(
	cd "$src_dir"
	find . -mindepth 1 -print0 | LC_ALL=C sort -z | \
		cpio --null --reproducible -o -H newc --owner=0:0 --quiet
) | lz4 -l -9 -c > "$out_file"
FAKEROOT_SH
}

build_cpio_lz4 "$IROOT" "$DIST_DIR/initramfs.cpio.lz4" 1

# Minimal vendor ramdisk (initramfs in init_boot.img carries userspace)
VROOT="$STAGE/vendor_ramdisk_root"
mkdir -p "$VROOT/dev" "$VROOT/proc" "$VROOT/sys"
chmod 0755 "$VROOT" "$VROOT/dev" "$VROOT/proc" "$VROOT/sys"
build_cpio_lz4 "$VROOT" "$DIST_DIR/vendor_ramdisk.cpio.lz4" 0

# Vendor bootconfig matching stock hardware parameters
cat >"$STAGE/bootconfig.txt" <<'EOF'
androidboot.hardware=qcom
androidboot.usbcontroller=a600000.dwc3
androidboot.console=0
EOF

cp "$KERNEL_IMAGE_GZ" "$DIST_DIR/Image.gz"
cp "$DTB_PRO" "$DIST_DIR/milos-nothing-asteroids-pro.dtb"

# Package Android Boot Image v4 set (boot.img, init_boot.img, vendor_boot.img)
mkbootimg \
	--header_version 4 \
	--kernel "$DIST_DIR/Image.gz" \
	--cmdline "$CMDLINE" \
	--output "$DIST_DIR/boot.img"

mkbootimg \
	--header_version 4 \
	--ramdisk "$DIST_DIR/initramfs.cpio.lz4" \
	--output "$DIST_DIR/init_boot.img"

mkbootimg \
	--header_version 4 \
	--pagesize "$BOOT_PAGE_SIZE" \
	--base "$BOOT_BASE" \
	--kernel_offset "$BOOT_KERNEL_OFFSET" \
	--ramdisk_offset "$BOOT_RAMDISK_OFFSET" \
	--tags_offset "$BOOT_TAGS_OFFSET" \
	--dtb_offset "$BOOT_DTB_OFFSET" \
	--dtb "$DIST_DIR/milos-nothing-asteroids-pro.dtb" \
	--vendor_cmdline "$VENDOR_CMDLINE" \
	--ramdisk_type platform \
	--ramdisk_name "" \
	--vendor_ramdisk_fragment "$DIST_DIR/vendor_ramdisk.cpio.lz4" \
	--vendor_bootconfig "$STAGE/bootconfig.txt" \
	--vendor_boot "$DIST_DIR/vendor_boot.img"

# Standalone Header v2 image (kernel + ramdisk + DTB) for `fastboot boot` testing
mkbootimg \
	--header_version 2 \
	--pagesize "$BOOT_PAGE_SIZE" \
	--base "$BOOT_BASE" \
	--kernel_offset "$BOOT_KERNEL_OFFSET" \
	--ramdisk_offset "$BOOT_RAMDISK_OFFSET" \
	--tags_offset "$BOOT_TAGS_OFFSET" \
	--dtb_offset "$BOOT_DTB_OFFSET" \
	--kernel "$DIST_DIR/Image.gz" \
	--ramdisk "$DIST_DIR/initramfs.cpio.lz4" \
	--dtb "$DIST_DIR/milos-nothing-asteroids-pro.dtb" \
	--cmdline "$CMDLINE" \
	--output "$DIST_DIR/boot-standalone.img"

# Empty DTBO table v0 (4096 bytes, 0 entries) for neutralizing dtbo_b
python3 - "$DIST_DIR/dtbo-empty.img" <<'PY'
import pathlib, struct, sys
hdr = struct.pack(">8I", 0xd7b7ab1e, 32, 32, 32, 0, 32, 4096, 0)
pathlib.Path(sys.argv[1]).write_bytes(hdr.ljust(4096, b"\x00"))
PY

# Single-entry matching no-op DTBO (matching A059P board/msm/oem/pmic IDs)
cat >"$STAGE/noop-dtbo.dts" <<'EOF'
/dts-v1/;

/ {
	qcom,pmic-id-size = <0x08>;
	qcom,pmic-id = <0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00>;
	model = "Qualcomm Technologies, Inc. Volcano QRD Pro";
	compatible = "qcom,volcano-qrd", "qcom,volcano", "qcom,volcanop-qrd", "qcom,volcanop", "qcom,qrd";
	qcom,msm-id = <0x280 0x10000 0x281 0x10000 0x27c 0x10000>;
	qcom,board-id = <0x0b 0x00>;
	qcom,oem-id = <0x02>;

	fragment@0 {
		target-path = "/";

		__overlay__ {
		};
	};

	__fixups__ {
	};
};
EOF
dtc -q -I dts -O dtb -o "$STAGE/noop.dtbo" "$STAGE/noop-dtbo.dts"
python3 - "$STAGE/noop.dtbo" "$DIST_DIR/dtbo-noop.img" <<'PY'
import pathlib, struct, sys
blob = pathlib.Path(sys.argv[1]).read_bytes()
total_sz = 64 + len(blob)
hdr = struct.pack(">8I", 0xd7b7ab1e, total_sz, 32, 32, 1, 32, 4096, 0)
entry = struct.pack(">8I", len(blob), 64, 0, 0, 0, 0, 0, 0)
img = hdr + entry + blob
pad = ((len(img) + 4095) // 4096) * 4096
pathlib.Path(sys.argv[2]).write_bytes(img.ljust(pad, b"\x00"))
PY

SIGNED_TAIL_OPT=""
if [ "$NO_STOCK_TAIL" -eq 0 ] && [ -n "$STOCK_BOOT" ] && [ -f "$STOCK_BOOT" ]; then
	python3 - "$DIST_DIR/boot.img" "$STOCK_BOOT" "$DIST_DIR/boot-signed-tail.img" <<'PY'
import lzma, pathlib, struct, sys

boot_prefix = pathlib.Path(sys.argv[1]).read_bytes()
stock_path = pathlib.Path(sys.argv[2])
out_path = pathlib.Path(sys.argv[3])

if stock_path.suffix == ".xz":
    stock = lzma.decompress(stock_path.read_bytes())
else:
    stock = stock_path.read_bytes()

TAIL_OFF = 13955072
VBMETA_OFF = 13971456
PART_SIZE = 100663296

if len(stock) != PART_SIZE:
    raise SystemExit(f"stock boot image size {len(stock)} != {PART_SIZE}")
if stock[TAIL_OFF:TAIL_OFF+4] != b"AVB0" or stock[VBMETA_OFF:VBMETA_OFF+4] != b"AVB0":
    raise SystemExit("stock boot image missing expected AVB0 records")
if stock[-64:-60] != b"AVBf":
    raise SystemExit("stock boot image missing terminal AVBf footer")
if len(boot_prefix) > TAIL_OFF:
    raise SystemExit(f"boot.img ({len(boot_prefix)} B) exceeds stock signed-tail offset {TAIL_OFF} B")

out = boot_prefix + bytes(TAIL_OFF - len(boot_prefix)) + stock[TAIL_OFF:]
assert len(out) == PART_SIZE
out_path.write_bytes(out)
PY
	SIGNED_TAIL_OPT="boot-signed-tail.img"
fi

VBOOT_SWAP_OPT=""
if [ "$NO_STOCK_TAIL" -eq 0 ] && [ -n "$STOCK_VENDOR_BOOT" ] && [ -f "$STOCK_VENDOR_BOOT" ]; then
	python3 - "$STOCK_VENDOR_BOOT" "$DIST_DIR/milos-nothing-asteroids-pro.dtb" "$DIST_DIR/vendor_boot-dtb-swap.img" <<'PY'
import lzma, pathlib, struct, sys

stock_path = pathlib.Path(sys.argv[1])
new_dtb = pathlib.Path(sys.argv[2]).read_bytes()
out_path = pathlib.Path(sys.argv[3])

stock = lzma.decompress(stock_path.read_bytes()) if stock_path.suffix == ".xz" else stock_path.read_bytes()

PART_SIZE = 100663296
VBMETA_OFF = 18255872
HDR_FMT = "<8s5I2048sI16sIIQ4I"

def align_up(n, p):
    return ((n + p - 1) // p) * p

def pad_page(b, p):
    rem = len(b) % p
    return b if rem == 0 else b + b"\x00" * (p - rem)

if len(stock) != PART_SIZE:
    raise SystemExit(f"stock vendor_boot size {len(stock)} != {PART_SIZE}")
if stock[VBMETA_OFF:VBMETA_OFF+4] != b"AVB0" or stock[-64:-60] != b"AVBf":
    raise SystemExit("stock vendor_boot missing expected AVB0/AVBf tail")

fields = list(struct.unpack_from(HDR_FMT, stock, 0))
magic, ver, psize, kaddr, raddr, rsz, cmdline, taddr, name, hsz, dtbsz, dtbaddr, vtab_sz, vtab_n, vtab_esz, bc_sz = fields
if magic != b"VNDRBOOT" or ver != 4 or hsz != 2128:
    raise SystemExit("unexpected stock vendor_boot header")

hdr_span = align_up(hsz, psize)
ramdisk_off = hdr_span
ramdisk_span = align_up(rsz, psize)
dtb_off = ramdisk_off + ramdisk_span
dtb_span = align_up(dtbsz, psize)
vtab_off = dtb_off + dtb_span
vtab_span = align_up(vtab_sz, psize)
bc_off = vtab_off + vtab_span

ramdisk_bytes = stock[ramdisk_off:ramdisk_off + rsz]
vtab_bytes = stock[vtab_off:vtab_off + vtab_sz]
bc_bytes = stock[bc_off:bc_off + bc_sz]

orig_cmd = fields[6].split(b"\x00", 1)[0].decode("ascii")
patched_cmd = " ".join(tok for tok in orig_cmd.split() if tok != "nosoftlockup").encode("ascii")
if len(patched_cmd) >= 2048:
    raise SystemExit(f"patched vendor cmdline too long ({len(patched_cmd)} B)")
fields[6] = patched_cmd.ljust(2048, b"\x00")
fields[10] = len(new_dtb)
new_hdr = struct.pack(HDR_FMT, *fields)
prefix = b"".join([
    pad_page(new_hdr, psize),
    pad_page(ramdisk_bytes, psize),
    pad_page(new_dtb, psize),
    pad_page(vtab_bytes, psize),
    pad_page(bc_bytes, psize),
])
if len(prefix) > VBMETA_OFF:
    raise SystemExit(f"rebuilt vendor_boot prefix ({len(prefix)} B) exceeds stock AVB0 offset {VBMETA_OFF}")

out = prefix + bytes(VBMETA_OFF - len(prefix)) + stock[VBMETA_OFF:]
assert len(out) == PART_SIZE
out_path.write_bytes(out)
PY
	VBOOT_SWAP_OPT="vendor_boot-dtb-swap.img"
fi

VBOOT_HYBRID_OPT=""
if [ "$NO_STOCK_TAIL" -eq 0 ] && [ -n "$STOCK_VENDOR_BOOT" ] && [ -f "$STOCK_VENDOR_BOOT" ]; then
	python3 "$ROOT/scripts/sm7635_hybrid_dtb.py" \
		--stock-vendor-boot "$STOCK_VENDOR_BOOT" \
		--output "$DIST_DIR/vendor_boot-hybrid.img"
	VBOOT_HYBRID_OPT="vendor_boot-hybrid.img"
fi

DTBO_SWAP_OPT=""
if [ "$NO_STOCK_TAIL" -eq 0 ] && [ -n "$STOCK_DTBO" ] && [ -f "$STOCK_DTBO" ]; then
	python3 - "$STOCK_DTBO" "$STAGE/noop.dtbo" "$DIST_DIR/dtbo-swap-65.img" <<'PY'
import lzma, pathlib, struct, sys

stock_path = pathlib.Path(sys.argv[1])
noop_blob = pathlib.Path(sys.argv[2]).read_bytes()
out_path = pathlib.Path(sys.argv[3])

stock = bytearray(lzma.decompress(stock_path.read_bytes()) if stock_path.suffix == ".xz" else stock_path.read_bytes())

PART_SIZE = 25165824
VBMETA_OFF = 20037632
ENTRY_IDX = 65

if len(stock) != PART_SIZE:
    raise SystemExit(f"stock dtbo size {len(stock)} != {PART_SIZE}")
if stock[VBMETA_OFF:VBMETA_OFF+4] != b"AVB0" or stock[-64:-60] != b"AVBf":
    raise SystemExit("stock dtbo missing expected AVB0/AVBf tail")

magic, total_sz, hdr_sz, entry_sz, entry_cnt, entries_off, page_sz, ver = struct.unpack_from(">8I", stock, 0)
if magic != 0xd7b7ab1e or entry_cnt <= ENTRY_IDX or entry_sz != 32:
    raise SystemExit("unexpected stock dtbo header")

blobs = []
metas = []
for idx in range(entry_cnt):
    ent_off = entries_off + idx * entry_sz
    old_sz, dt_off, dt_id, dt_rev, c0, c1, c2, c3 = struct.unpack_from(">8I", stock, ent_off)
    if idx == ENTRY_IDX and len(noop_blob) > old_sz:
        raise SystemExit(f"noop.dtbo ({len(noop_blob)} B) exceeds slot 65 size ({old_sz} B)")
    metas.append((dt_id, dt_rev, c0, c1, c2, c3))
    blobs.append(noop_blob if idx == ENTRY_IDX else bytes(stock[dt_off:dt_off + old_sz]))

cur = entries_off + entry_cnt * entry_sz
for idx in range(entry_cnt):
    blob = blobs[idx]
    ent_off = entries_off + idx * entry_sz
    dt_id, dt_rev, c0, c1, c2, c3 = metas[idx]
    struct.pack_into(">8I", stock, ent_off, len(blob), cur, dt_id, dt_rev, c0, c1, c2, c3)
    stock[cur:cur + len(blob)] = blob
    cur += len(blob)

if cur > VBMETA_OFF:
    raise SystemExit(f"repacked dtbo total_size ({cur}) exceeds AVB0 offset {VBMETA_OFF}")
stock[cur:VBMETA_OFF] = b"\x00" * (VBMETA_OFF - cur)
struct.pack_into(">I", stock, 4, cur)
out_path.write_bytes(bytes(stock))
PY
	DTBO_SWAP_OPT="dtbo-swap-65.img"
fi

(
	cd "$DIST_DIR"
	sha256sum boot.img $SIGNED_TAIL_OPT init_boot.img vendor_boot.img $VBOOT_SWAP_OPT $VBOOT_HYBRID_OPT boot-standalone.img \
		dtbo-empty.img dtbo-noop.img $DTBO_SWAP_OPT Image.gz milos-nothing-asteroids-pro.dtb \
		initramfs.cpio.lz4 vendor_ramdisk.cpio.lz4 > SHA256SUMS
)

echo ""
echo "=== Built SM7635 boot images in $DIST_DIR ==="
cat "$DIST_DIR/SHA256SUMS"
