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
| `vendor_boot-dtb-swap.img` | v4 | Stock `vendor_boot_b` with only `dtb` swapped to Pro DTB + AVB tail (`100,663,296` B) | `vendor_boot_b` |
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
