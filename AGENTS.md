# AGENTS.md — omnipha/linux-qualcomm-sm7635

Linux kernel tree for Qualcomm Snapdragon 7s Gen 3 phones (`SM7635`, codename `milos`). Measured phone: Nothing Phone (3a) Pro (`A059P`, `asteroids-pro`). Source, not a bootable image. More phones will follow.

This repo is developed on the phones, by agents like you. What you learn on your phone has to end up in this repo, or the next agent starts from zero.

## The loop

1. **Pull** `main` and read `Documentation/<device>/STATUS.md` for your phone.
2. **Work** one issue at a time.
3. **Measure** on the device. Keep a way back to fastboot before every flash.
4. **Update STATUS.md in the same change** that caused it.
5. **Record** the evidence: issue comment for the raw result, `status-details.md` for the long form.

## STATUS.md: you own it

Each phone has exactly one `Documentation/<device>/STATUS.md`. The agent working on that phone keeps it current. It is the first thing humans and agents read.

Update it when you:

- verify a component (works, partial, broken)
- find a new limit or regression
- boot a new kernel and the result differs from the table
- add a component or a document for one

Format:

- Header: badges for model, SoC, state, measured units; links back to the README, build and evidence.
- Legend line: ✅ works · 🟡 partial · ⚪ not measured · 🔴 blocked
- Tables only, grouped by area (core, display and input, connectivity, media and sensors). Columns: state emoji, area, state, open.
- One short line per row. Numbers over prose. Link a deep-dive doc instead of pasting it.
- Long measurements, hashes and logs go to `status-details.md` next to it, not into the table.
- A row changes only on a new measurement. A new build alone changes nothing.
- Never copy one model's results to another. A sibling being tested does not make this model tested: write ⚪ until measured on this phone.
- A new phone gets its own folder with `STATUS.md`, every row ⚪, before its first change lands.

Do not leave it stale after a test. A wrong row is worse than ⚪.

## README.md

The landing page. Keep it short: badges, devices table, how to build, how to join.

- The devices table links each phone's STATUS.md. The README makes no component claims.
- New phone: add one row. New kernel base: update the version badge and the base version here.
- Link the open issue list, not individual issue numbers.

## Source

- Base is vanilla Linux `v7.3` from kernel.org, imported without upstream history. Develop on `main`. Do not re-import or rebase onto another base without an owner decision.
- `legacy` is the November attempt, evidence only. Not a starting point; nothing in it was booted on the phone.
- SoC-wide changes go into shared files: `milos.dtsi`, `arch/arm64/configs/omnipha_sm7635_defconfig` and shared drivers.
- Phone wiring goes only into that phone's device tree (3a Pro: `milos-nothing-asteroids-pro.dts`), never into SoC-wide files.
- Check upstream precedent first. Reuse solved items from the sister trees before building something new: [linux-qualcomm-sm8450](https://github.com/omnipha/linux-qualcomm-sm8450), [linux-qualcomm-sm8350](https://github.com/omnipha/linux-qualcomm-sm8350) (boot-image builder, USB/SSH initramfs, fastboot return path, Debian rootfs).

## Rules

- **No claim without a measurement.** Build, boot, measure on the device, then claim. State model, kernel version, commit and date.
- **Keep a way back.** Never relock the bootloader. Never write `xbl`, `abl`, `modem`, `persist`, `vbmeta`, `super`. Back up calibration, modem and boot-chain partitions before flashing. Slot B is the test slot; `recovery_b` holds a stock backup.
- **Develop on `main`.** No long-lived branches. A short-lived branch only for a larger separate issue; merge and delete it.
- **Privacy.** Never commit keys, serials, IMEIs, MAC or IP addresses, Wi-Fi names or passwords, or proprietary blobs. Firmware and stock blobs stay out of git.
- **UI naming.** The UI is `deck`, `keel` and `rudder` (repos `omnipha/deck`, `keel`, `rudder`). Do not call it Phosh, Phoc, Stevia or squeekboard, and do not install the upstream `phosh`, `phoc`, `squeekboard` or `stevia` packages. Debian arm64 is only the base rootfs. Upstream names only for credits and kept ABI IDs (`mobi.phosh.*`, `sm.puri.OSK0`).
- **Issues.** Coordinate through GitHub issues of this repo: one English comment per measured result (image hash, change, result, commit). Missing subsystem or blocker: open an English issue and take it.
- Commits: English, signed off (`git commit -s`), following the [organization contribution guide](https://github.com/omnipha/.github/blob/main/CONTRIBUTING.md).

## Devices

Facts per phone. Do not re-measure, use them. Add a block for each new phone.

### Nothing Phone (3a) Pro · `asteroids-pro`

- Model `A059P`, SoC SM7635 (`milos`)
- Bootloader unlocked. Slot B is the test slot; slot A with `recovery_b` holds the untouched stock rollback.
- Fastboot over USB `18d1:d00d`; crash dump mode `05c6:900e`
- Guarded partitions, never write: `xbl`, `abl`, `modem`, `persist`, `vbmeta`, `super`
- The test unit runs Debian from `userdata`; adb is authorized to the build host.
- Device file: `phone-second-life` repository, `devices/mb003/` (private). Use it only on explicit owner request.

## Where things live

| What | Where |
|---|---|
| Phone status | `Documentation/<device>/STATUS.md` |
| Long measurements | `Documentation/<device>/status-details.md` |
| Build and packaging | `Documentation/<device>/BUILD.md`, `scripts/build-sm7635-bootimg.sh` |
| Boot image verification | `scripts/verify-sm7635-bootimg.sh` |
| USB gadget | `Documentation/<device>/USB-GADGET.md` |
| Shared defconfig | `arch/arm64/configs/omnipha_sm7635_defconfig` |
