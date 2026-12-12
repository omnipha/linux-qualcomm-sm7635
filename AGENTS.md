# AGENTS.md — linux-qualcomm-sm7635

Kernel source tree for the Qualcomm Snapdragon 7s Gen 3 platform (`SM7635`, codename `milos` / Volcano). First target: Nothing Phone (3a) Pro (`A059P`, `asteroids-pro`). This is source, not a bootable image.

## Source policy

- Base is vanilla Linux `v7.3`, imported without upstream history as `98ecbbbe`. Do not re-import or rebase onto another base without an explicit owner decision.
- Develop on `main`.
- `legacy` (`0fd1b1e03`) is the November 2026 attempt. Read it as evidence. Do not merge it back as the new starting point.
- Changes that apply to every SM7635 device belong in shared files (`milos.dtsi`, a shared defconfig, shared drivers).
- Device-specific wiring belongs only in the device tree, never in the SoC file.
- Check upstream precedent first.

## Reference repos (read first)

- `~/github_repos/linux-qualcomm-sm8450` (mb009, realme GT 2 Pro): flat 7.3 base, defconfig, boot-image builder, USB gadget + SSH initramfs, autonomous fastboot return (reboot reason, panic path, no-USB timer), display console, Debian rootfs on a data partition. Docs: `Documentation/realme-gt2pro/`, `STATUS.md`. 
- `~/github_repos/linux-qualcomm-sm8350` (active, `main`): check for solved bring-up items (UFS, USB, clocks, QoS/NoC, ramoops, watchdog) and its `AGENTS.md` rules.
- Reference-first workflow:
  1. Before each new bisect step or driver/DT change, grep both reference repos for the same subsystem and adapt the working approach to SM7635 / Milos.
  2. Cite the reference commit in commit messages and issue comments.
  3. When SM7635 differs (Milos DT, Gunyah watchdog, Nothing stock live FDT), record the difference in the issue.
  4. Build, image layout, and return-path patterns follow `linux-qualcomm-sm8450` unless measured otherwise on `mb003`.

## Device facts

- SoC: SM7635 (Milos / Volcano), Snapdragon 7s Gen 3
- First unit: Nothing Phone (3a) Pro, A059P, Fastboot product `pineapple`, bootloader unlocked
- Fastboot USB `18d1:d00d`. Crash dump `05c6:900e`.
- Guarded, never flash or relock without owner approval: `xbl`, `abl`, `modem`, `persist`, `vbmeta`, `super`, and slot A boot partitions
- Slot B is the test slot. `recovery_b` has a stock backup.

## Reporting results

Claim a measurement only for the exact unit, and state model, kernel version, commit, and date. Untested hardware is not working hardware.

## Contributing

- Sign commits (`git commit -s`). English commit messages.
- Never commit or log secrets.

## Userspace stack
Own stack only: **keel** (compositor, phoc fork), **deck** (shell, phosh fork), **rudder** (on-screen keyboard, stevia fork); repos `omnipha/keel`, `omnipha/deck`, `omnipha/rudder`. Never use or document upstream phosh, phoc, squeekboard or stevia for new work. Debian arm64 is only the base rootfs.

## Coordination
- All coordination and progress go through GitHub issues of this repo (comment per measured result: image hash, change, result, commit). Supervisor and worker read and write issues only.
- No workbook sheets, no per-flash sheets, no files in `phone-second-life` for routine progress. `phone-second-life` is only for a fundamental failure write-up that the owner asks for.
- Missing subsystem or blocker: open an English issue yourself, no prose, and take it.

## Verified, do not re-test
- Speaker output (#16): owner-verified audible 2026-12-12. No tone playback on new images; `aplay -l` + dmesg only.
- Rule: when the owner confirms a function, write "DONE, owner-verified" at the top of its issue and do not repeat the test.
