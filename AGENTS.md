# AGENTS.md — linux-qualcomm-sm7635

Kernel source tree for the Qualcomm Snapdragon 7s Gen 3 platform (`SM7635`, codename `milos` / Volcano). First target: Nothing Phone (3a) Pro (`A059P`, `asteroids-pro`). This is source, not a bootable image.

## Source policy

- Base is vanilla Linux `v7.3`, imported without upstream history as `98ecbbbe`. Do not re-import or rebase onto another base without an explicit owner decision.
- Develop on `main`.
- `legacy` (`0fd1b1e03`) is the November 2026 attempt. Read it as evidence. Do not merge it back as the new starting point.
- Changes that apply to every SM7635 device belong in shared files (`milos.dtsi`, a shared defconfig, shared drivers).
- Device-specific wiring belongs only in the device tree, never in the SoC file.
- Check upstream precedent first.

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
