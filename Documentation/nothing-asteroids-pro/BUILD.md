# Building Reproducible Boot Images — Nothing Phone (3a) Pro (`SM7635` / `A059P`)

This document describes how to build and verify reproducible Linux `7.3` boot images for the Nothing Phone (3a) Pro (`A059P`, unit `mb003`).

## 1. Prerequisites

Host packages required on Ubuntu/Debian `x86_64`:

- LLVM/Clang (`clang`, `ld.lld`, `llvm-objcopy`, e.g. `/usr/lib/llvm-17/bin`)
- `gcc-aarch64-linux-gnu` (for static arm64 `dropbear` and `restart2`)
- `mkbootimg`, `unpack_bootimg`
- `device-tree-compiler` (`dtc`)
- `cpio`, `lz4`, `fakeroot`, `dpkg-deb`, `curl`, `python3`, `qemu-user` (optional smoke test)

A host SSH public key (`~/.ssh/id_ed25519.pub` or `--pubkey PATH`) must exist on the build host. It is baked into `root/.ssh/authorized_keys` inside the generated initramfs at build time and is **never** committed to git.

## 2. Build and Verify

Run from the repository root:

```sh
./scripts/build-sm7635-bootimg.sh
./scripts/verify-sm7635-bootimg.sh
```

Useful options:

- `--clean`: remove `out/` before rebuilding (`O=out`).
- `--skip-kernel`: repackage boot images from an existing `out/` kernel build.
- `--pubkey PATH`: override the SSH public key baked into `initramfs.cpio.lz4`.
- `--stock-boot PATH`: stock `boot_a/b` image (`.img` or `.img.xz`) used to preserve the stock AVB signed tail (`13,955,072..100,663,296`) in `boot-signed-tail.img`.
- `--stock-vendor-boot PATH`: stock `vendor_boot_a/b` image (`.img` or `.img.xz`) used to build `vendor_boot-dtb-swap.img` (preserving stock header, `vendor_ramdisk00`, `bootconfig`, and AVB tail `18,255,872..100,663,296`).
- `--stock-dtbo PATH`: stock `dtbo_a/b` image (`.img` or `.img.xz`) used to build `dtbo-swap-65.img` (preserving all 76 entries and AVB tail `20,037,632..25,165,824`, replacing entry 65 with a no-op overlay).
- `--no-stock-tail`: skip generating signed-tail stock-envelope images.

The script pins `SOURCE_DATE_EPOCH`, `KBUILD_BUILD_TIMESTAMP`, `LC_ALL=C`, `TZ=UTC0`, `cpio --reproducible --owner=0:0`, and `lz4 -l -9` so repeated runs against identical inputs produce identical SHA-256 checksums.

## 3. Produced Artifacts (`out/dist/`)

| Artifact | Header | Contents | Target Partition |
|---|---|---|---|
| `boot.img` | v4 | Gzipped `Image.gz` + cmdline | `boot_b` (when unpadded) |
| `boot-signed-tail.img` | v4 | `boot.img` padded to `13,955,072` B + stock AVB tail (`100,663,296` B) | `boot_b` (when stock reference present) |
| `init_boot.img` | v4 | `initramfs.cpio.lz4` (BusyBox, Dropbear, `gadget-setup.sh`, `reboot-bootloader`) | `init_boot_b` |
| `vendor_boot.img` | v4 | `milos-nothing-asteroids-pro.dtb` + `vendor_ramdisk.cpio.lz4` + `bootconfig` | `vendor_boot_b` (unpadded) |
| `vendor_boot-dtb-swap.img` | v4 | Stock `vendor_boot_b` with only `dtb` swapped to Pro DTB + AVB tail (`100,663,296` B) | Diagnostic only |
| `vendor_boot-hybrid.img` | v4 | Stock `vendor_boot_b` patching Volcano DTB #9 in-place via [`scripts/sm7635_hybrid_dtb.py`](../../scripts/sm7635_hybrid_dtb.py) + AVB tail (`100,663,296` B) | `vendor_boot_b` |
| `boot-standalone.img` | v2 | `Image.gz` + `initramfs.cpio.lz4` + `milos-nothing-asteroids-pro.dtb` | `fastboot boot` test |
| `dtbo-empty.img` | DTBO v0 | Empty 0-entry DTBO table (4096 B) | `dtbo_b` (unmatched) |
| `dtbo-noop.img` | DTBO v0 | 1-entry matching no-op DTBO overlay (4096 B) | `dtbo_b` |
| `dtbo-swap-65.img` | DTBO v0 | Stock `dtbo_b` with entry 65 swapped to no-op + AVB tail (`25,165,824` B) | `dtbo_b` |

Stock header geometry matched from `~/phone-second-life-data/mb003/parts/`:

- `--pagesize 4096`
- `--base 0x00000000`
- `--kernel_offset 0x00008000`
- `--ramdisk_offset 0x01000000`
- `--tags_offset 0x00000100`
- `--dtb_offset 0x01f00000`

## 4. Stock Rollback Images

Verified stock rollback partitions for `mb003` are archived in `~/github_repos/phone-second-life/devices/mb003/boot/stock-2026-10-19/` (`.xz` images with `SHA256SUMS` and `parts-a/b.sha256`). Testing on Slot B (`boot_b`, `init_boot_b`, `vendor_boot_b`, `dtbo_b`) leaves Slot A untouched so rollback is `fastboot --set-active=a`.

Never write `xbl*`, `abl`, `devcfg`, `modem*`, `persist`, `vbmeta*`, or `super`, and never relock the bootloader.

## 5. Default Cmdline & Autonomous Recovery Timers

- **Default boot cmdline (`CMDLINE` override in `scripts/build-sm7635-bootimg.sh`):**
  `earlycon=tty0 console=tty0 console=ttyGS0 ignore_loglevel loglevel=8 printk.time=1 clk_ignore_unused pd_ignore_unused oops=panic panic=60 sm7635_watchdog=600 panic_on_no_udc=1 initcall_blacklist=qnoc_driver_init maxcpus=1` (`VENDOR_CMDLINE` appends `bootconfig`; `vendor_boot-hybrid.img` and `vendor_boot-dtb-swap.img` strip stock `nosoftlockup` so softlockup-panic stays armed).
- **USB gadget wait (`gadget-setup.sh`):** `UDC_TIMEOUT_S` defaults to `25` s (override via env var).
- **Initramfs watchdog (`initramfs-init`):** defaults to `600` s (`sm7635_watchdog=<seconds>` or `reboot_bootloader_after=<seconds>`, `0` disables); writes `0x02` (`bootloader`) via `/sbin/reboot-bootloader` unless `/run/keep` exists.
- **No-UDC failure path:** logs `devices_deferred` and filtered `dmesg` to `/dev/kmsg` and `/dev/tty0`; if `panic_on_no_udc=1` is passed on cmdline, invokes `sysrq-c` directly so `panic=<N>` controls the hold duration, otherwise sleeps `15` s and invokes `/sbin/reboot-bootloader 2`.
- **Reboot-mode, watchdog & panic defaults:** `pmk8550.dtsi` wires `nvmem-reboot-mode` (`pmk8550_sdam_2` `0x7100`, `reboot-reason@48`, `bits <1 7>`, `mode-bootloader = <0x02>`), with `CONFIG_SPMI=y`, `CONFIG_SPMI_MSM_PMIC_ARB=y`, `CONFIG_NVMEM_SPMI_SDAM=y`, `CONFIG_NVMEM_REBOOT_MODE=y`, `CONFIG_GUNYAH_WATCHDOG=y` (`qcom,gh-watchdog`, `max_hw_heartbeat_ms`), `CONFIG_WATCHDOG_SYSFS=y`, `CONFIG_PANIC_ON_OOPS=y`, `CONFIG_BOOTPARAM_SOFTLOCKUP_PANIC=1`, and `CONFIG_BOOTPARAM_HUNG_TASK_PANIC=1`. Note that stock `live-fdt.dts` exposes `qcom,gh-watchdog` (Gunyah hypervisor watchdog) and no APSS `kpss-wdt` block.
- **Tiered recovery chain & ABL boundary:**
  - **Tier 0a (kernel probe `t ~ 0.18–0.20s` to `initramfs`):** `gunyah_wdt.early_timeout=30` arms `/dev/watchdog0` (`30s` hardware reset) and `nvmem_reboot_mode.early_boot_guard=1` writes `0x02` (`bootloader`) to PMK8550 SDAM `0x48` on probe (`nvmem_reboot_mode_write()` normalized to `0` on success so `early boot guard armed` logs cleanly). Any panic (`oops=panic panic=5`) or hang before `initramfs` `guard_handle_newroot()` resets into fastboot (`18d1:d00d`).
  - **Tier 0b (armed `switch_root`..`confirm` window):** On Attempt 1 (`MODE=armed`, `ATTEMPTS < MAX_ATTEMPTS`), `initramfs-init` clears SDAM `0x48` to `0x00` (so any reset routes to Attempt 2 automatic rollback rather than halting in fastboot), pings `/dev/watchdog0` without magic-close `'V'` right before `switch_root`, and `sm7635-watchdog` (`sysinit.target`) adopts and pets `/dev/watchdog0` every `5s` until `sm7635-guard-confirm` (`600s` hold) confirms or `720s` expires (`reboot -f` -> Attempt 2 rollback). On unarmed boots, rollback, or initramfs Dropbear fallback, `watchdog0` is disarmed via `'V'`.
  - **Tier 1 (`initramfs` Slot B rollback):** On Attempt 2 (`ATTEMPTS >= MAX_ATTEMPTS`), `guard_handle_newroot()` archives `/run/pstore/*` + `dmesg`, restores `vendor_boot_b`/`boot_b` (and `init_boot_b` if targeted) from verified SHA-256 fallbacks in `/var/lib/sm7635-guard/fallback/`, sets `MODE=rolled_back`, and reboots into known-good Slot B.
  - **Hard boundary (ABL / `< 0.2s` pre-probe resets):** Resets inside ABL (such as standalone DTB `+14–15s` ABL resets) or in Linux before `nvmem_reboot_mode`/`gunyah_wdt` probe cannot be caught by Linux or `initramfs`; GPT A/B `boot_b` `tries=7` (`0x003f`) was also observed unchanged across boots on `mb003`. Standalone-DTB ABL tests still require host fastboot rescue readiness.
  - **Verification:** `scripts/test-sm7635-recovery.sh --live` verifies shell syntax, sandboxed Attempt 1 -> Attempt 2 rollback transitions, dry-run `init_boot` repack, live cmdline/sysfs guard parameters, and `/usr/local/sbin` parity. Live `/dev/watchdog0` open/ping/`timeleft=30`/magic-close `'V'` handoff was verified on `mb003`; live `a25c2e6f6845` reset/WDT-expiry recovery was not triggered per coordinator hold.
