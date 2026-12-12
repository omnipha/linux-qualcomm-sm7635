# AGENTS.md — linux-qualcomm-sm7635

Kernel tree for Qualcomm SM7635 (`milos`, Snapdragon 7s Gen 3). First target: Nothing Phone (3a) Pro (`A059P`, `asteroids-pro`, mb003).

## Source

- Base is vanilla Linux `v7.3` (`98ecbbbe`). Develop on `main`.
- `legacy` (`0fd1b1e03`) is the November attempt: evidence only.
- SoC-wide changes go in shared files (`milos.dtsi`, defconfig, drivers). Device wiring goes in the device tree.
- Check upstream precedent first. Reuse solved items from `~/github_repos/linux-qualcomm-sm8450` (flat 7.3 base, boot-image builder, USB/SSH initramfs, fastboot return path, Debian rootfs) and `~/github_repos/linux-qualcomm-sm8350`.

## Device

- Fastboot `18d1:d00d`, crash dump `05c6:900e`. Slot B is the test slot, `recovery_b` has a stock backup.
- Bootloader stays unlocked. Never write `xbl`, `abl`, `modem`, `persist`, `vbmeta`, `super`.

## Userspace

Own stack only: **keel** (compositor), **deck** (shell), **rudder** (on-screen keyboard) from `omnipha/keel`, `omnipha/deck`, `omnipha/rudder`. No upstream phosh, phoc, squeekboard, stevia. Debian arm64 is only the base rootfs.

## Work

- Coordinate through GitHub issues of this repo: one English comment per measured result (image hash, change, result, commit). No workbook sheets.
- Missing subsystem or blocker: open an English issue and take it.
- `phone-second-life` only on explicit owner request (device file, photos).
- Commits: `git commit -s`, English. No secrets, firmware or stock blobs in git.
