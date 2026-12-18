#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Non-destructive verification suite for SM7635 early-boot and Slot B recovery.
set -euo pipefail

ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
LIVE=0
BASE_INIT_BOOT=""

usage() {
	cat <<EOF
Usage: $(basename "$0") [--live] [--base-init-boot PATH]

Runs non-destructive checks on the SM7635 recovery stack:
  - shell syntax and helper parity
  - sandboxed initramfs guard_handle_newroot Attempt 1 -> Attempt 2 simulation
  - dry-run init_boot.img repack verifying updated /init payload and size <= 8 MiB
  - (with --live) on-device kernel/DT/sysfs checks for Tier 0a/0b/1
EOF
}

while [ "$#" -gt 0 ]; do
	case "$1" in
		--live) LIVE=1; shift ;;
		--base-init-boot) BASE_INIT_BOOT="$2"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) echo "error: unknown option: $1" >&2; exit 2 ;;
	esac
done

TMP=$(mktemp -d "${TMPDIR:-/tmp}/sm7635-rec-test.XXXXXXXX")
trap 'rm -rf "$TMP"' EXIT

pass() { printf '[PASS] %s\n' "$1"; }
fail() { printf '[FAIL] %s\n' "$1" >&2; exit 1; }
skip() { printf '[SKIP] %s\n' "$1"; }

# 1. Shell syntax checks
for f in \
	"$ROOT/Documentation/nothing-asteroids-pro/initramfs-init" \
	"$ROOT/Documentation/nothing-asteroids-pro/sm7635-watchdog" \
	"$ROOT/Documentation/nothing-asteroids-pro/sm7635-guard-confirm" \
	"$ROOT/Documentation/nothing-asteroids-pro/reboot-fastboot" \
	"$ROOT/scripts/sm7635-guard"; do
	sh -n "$f" || fail "sh -n $f"
done
pass "shell syntax (sh -n) on all recovery scripts"

# 2. Simulate guard_handle_newroot Attempt 1 (SDAM cleared, WDT kept) -> Attempt 2 (rollback branch)
python3 - "$ROOT/Documentation/nothing-asteroids-pro/initramfs-init" "$TMP" <<'PY'
import pathlib, subprocess, sys

init_text = pathlib.Path(sys.argv[1]).read_text()
tmp = pathlib.Path(sys.argv[2])

# Extract guard functions cleanly via markers
start = init_text.index("clear_early_reboot_reason()")
end = init_text.index("# Try persistent ext4 rootfs")
funcs = init_text[start:end]

# Rewrite device paths to sandboxed files in tmp for unit verification
sandbox_funcs = (
    funcs.replace("/sys/devices/platform/soc/*qcom,spmi/spmi-0/0-00/*sdam@7100*/spmi_sdam*/nvmem", f"{tmp}/sdam_nvmem")
         .replace("/dev/watchdog0", f"{tmp}/watchdog0")
         .replace("/dev/watchdog1", f"{tmp}/watchdog1")
         .replace("/sys/class/watchdog/${_wd##*/}/state", f"{tmp}/wdt_state")
         .replace("/newroot/var/lib/sm7635-guard", f"{tmp}/guard")
         .replace("/run/pstore/*", f"{tmp}/pstore/*")
         .replace("/dev/sde51", f"{tmp}/sde51")
         .replace("/dev/sde40", f"{tmp}/sde40")
         .replace("/dev/sde55", f"{tmp}/sde55")
         .replace("/sys/class/block/${_dev##*/}/uevent", f"{tmp}/uevent_${{_dev##*/}}")
         .replace("/sys/class/block/${_dev##*/}/size", f"{tmp}/size_${{_dev##*/}}")
         .replace("/proc/sys/vm/drop_caches", f"{tmp}/drop_caches")
         .replace("exec /bin/reboot -f", "echo SIMULATED_REBOOT >> " + str(tmp / "events.log") + "; exit 0")
         .replace("exec /sbin/reboot-bootloader 2", "echo SIMULATED_FASTBOOT >> " + str(tmp / "events.log") + "; exit 1")
         .replace("umount /newroot 2>/dev/null || true", "true")
         .replace("sync\n", "true\n")
)

(tmp / "guard").mkdir(parents=True, exist_ok=True)
(tmp / "guard" / "fallback").mkdir(parents=True, exist_ok=True)
(tmp / "pstore").mkdir(parents=True, exist_ok=True)
(tmp / "pstore" / "console-ramoops-0").write_text("oops log\n")
(tmp / "sdam_nvmem").write_bytes(b"\x02" * 80)
(tmp / "watchdog0").write_text("")
(tmp / "wdt_state").write_text("active\n")

fb_vboot = b"GOOD_VBOOT" + b"\x00" * (4096 - 10)
fb_boot = b"GOOD_BOOT_" + b"\x00" * (4096 - 10)
bad_vboot = b"BAD__VBOOT" + b"\x00" * (4096 - 10)
import hashlib
good_v_sha = hashlib.sha256(fb_vboot).hexdigest()
good_b_sha = hashlib.sha256(fb_boot).hexdigest()
(tmp / "guard" / "fallback" / "vendor_boot_b.img").write_bytes(fb_vboot)
(tmp / "guard" / "fallback" / "boot_b.img").write_bytes(fb_boot)
(tmp / "sde51").write_bytes(bad_vboot)
(tmp / "sde40").write_bytes(fb_boot)
(tmp / "sde55").write_bytes(b"\x00" * 4096)
for name, lbl in [("sde51", "vendor_boot_b"), ("sde40", "boot_b"), ("sde55", "init_boot_b")]:
    (tmp / f"uevent_{name}").write_text(f"PARTNAME={lbl}\n")
    (tmp / f"size_{name}").write_text("8\n")

(tmp / "guard" / "state").write_text(
    f"MODE=armed\nTARGET=vendor_boot_b\nATTEMPTS=0\nMAX_ATTEMPTS=1\n"
    f"GOOD_BOOT_SHA256={good_b_sha}\nGOOD_VENDOR_BOOT_SHA256={good_v_sha}\n"
    f"GOOD_INIT_BOOT_SHA256=\nEXP_BOOT_SHA256=\nEXP_VENDOR_BOOT_SHA256=\n"
    f"EXP_INIT_BOOT_SHA256=\nROLLBACK_STATUS=\nARMED_UTC=2026-12-18T00:00:00Z\n"
    f"CONFIRMED_UTC=\nNOTE=test\n"
)

harness = f"""#!/bin/sh
set -eu
sm7635_no_guard=0
log() {{ printf '%s\\n' "$*" >> {tmp}/events.log; }}
{sandbox_funcs}
guard_handle_newroot
"""
script = tmp / "harness.sh"
script.write_text(harness)

# Attempt 1: should increment ATTEMPTS=1, clear SDAM offset 72 to 0x00, keep watchdog0 untouched
subprocess.check_call(["sh", str(script)])
st1 = (tmp / "guard" / "state").read_text()
assert "MODE=armed\n" in st1 and "ATTEMPTS=1\n" in st1, st1
assert (tmp / "sdam_nvmem").read_bytes()[72] == 0, "SDAM 0x48 not cleared on Attempt 1"
assert (tmp / "watchdog0").read_text() == "", "watchdog0 should NOT be disarmed with V on Attempt 1"

# Attempt 2: should restore sde51 from fallback, set MODE=rolled_back, save pstore, and trigger reboot
subprocess.check_call(["sh", str(script)])
st2 = (tmp / "guard" / "state").read_text()
assert "MODE=rolled_back\n" in st2 and "ROLLBACK_STATUS=ok\n" in st2, st2
assert (tmp / "sde51").read_bytes() == fb_vboot, "vendor_boot_b fallback not restored"
assert (tmp / "guard" / "last-failure" / "console-ramoops-0").exists(), "pstore not archived"
PY
pass "sandboxed initramfs Attempt 1 (SDAM clear + WDT kept) -> Attempt 2 rollback"

# 3. Dry-run repack init_boot.img if a base init_boot image exists
if [ -z "$BASE_INIT_BOOT" ]; then
	for cand in \
		"$HOME/backups/init_boot_b.f526f86ab5a6.img" \
		"$HOME/backups/init_boot_b.d84f767e9.img"; do
		if [ -f "$cand" ]; then
			BASE_INIT_BOOT="$cand"
			break
		fi
	done
fi

if [ -n "$BASE_INIT_BOOT" ] && command -v unpack_bootimg >/dev/null 2>&1 && command -v mkbootimg >/dev/null 2>&1; then
	python3 "$ROOT/scripts/sm7635-repack-initboot.py" \
		--base-init-boot "$BASE_INIT_BOOT" \
		--init "$ROOT/Documentation/nothing-asteroids-pro/initramfs-init" \
		--output "$TMP/init_boot-test.img" \
		--preserve-avb-footer >/dev/null
	sz=$(wc -c < "$TMP/init_boot-test.img")
	[ "$sz" -eq 8388608 ] || fail "repacked init_boot size $sz != 8388608"
	mkdir -p "$TMP/unp" "$TMP/cpio"
	unpack_bootimg --boot_img "$TMP/init_boot-test.img" --out "$TMP/unp" >/dev/null
	(cd "$TMP/cpio" && lz4 -d -c "$TMP/unp/ramdisk" | cpio -id --quiet init)
	cmp -s "$TMP/cpio/init" "$ROOT/Documentation/nothing-asteroids-pro/initramfs-init" || fail "repacked /init mismatch"
	pass "dry-run init_boot repack (8388608 B, /init payload verified)"
else
	skip "dry-run init_boot repack (missing base init_boot or mkbootimg/unpack_bootimg)"
fi

# 4. Live device checks (--live)
if [ "$LIVE" -eq 1 ]; then
	cmdline=$(cat /proc/cmdline)
	for tok in "nvmem_reboot_mode.early_boot_guard=1" "gunyah_wdt.early_timeout=" "oops=panic" "panic=" "sm7635_watchdog="; do
		printf '%s' "$cmdline" | grep -q "$tok" || fail "cmdline missing $tok"
	done
	pass "live cmdline guard parameters present"

	[ "$(cat /sys/module/nvmem_reboot_mode/parameters/early_boot_guard)" = "Y" ] || fail "early_boot_guard != Y"
	grep -q "bootloader" /sys/class/reboot-mode/nvmem-reboot-mode/reboot_modes || fail "reboot_modes missing bootloader"
	[ "$(cat /sys/class/watchdog/watchdog0/identity)" = "Gunyah Watchdog" ] || fail "watchdog0 != Gunyah Watchdog"
	[ "$(cat /sys/class/watchdog/watchdog0/state)" = "inactive" ] || fail "watchdog0 not inactive in idle state"
	pass "live nvmem-reboot-mode + Gunyah Watchdog sysfs checks"

	for pair in \
		"scripts/sm7635-guard:/usr/local/sbin/sm7635-guard" \
		"Documentation/nothing-asteroids-pro/sm7635-guard-confirm:/usr/local/sbin/sm7635-guard-confirm" \
		"Documentation/nothing-asteroids-pro/sm7635-watchdog:/usr/local/sbin/sm7635-watchdog"; do
		src="$ROOT/${pair%%:*}"
		dst="${pair#*:}"
		if [ -r "$dst" ]; then
			cmp -s "$src" "$dst" || fail "installed mismatch: $dst != $src"
		fi
	done
	pass "installed /usr/local/sbin/sm7635-* parity"
fi
