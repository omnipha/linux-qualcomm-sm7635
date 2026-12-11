# Linux on Qualcomm SM7635

Mainline-based Linux kernel tree for devices using the Qualcomm Snapdragon 7s Gen 3 platform (`SM7635`, Qualcomm codename `milos`, also called Volcano). The first target is the Nothing Phone (3a) Pro (`A059P`, `asteroids-pro`).

This is a kernel source tree, not a bootable image and not an installer.

## Source

- Upstream: [kernel.org stable Linux](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git)
- Base tag: `v7.3` (`c03c1a14507dfaf8b856c2608f9ac216021fc222`)
- Linux version: 7.3.0
- History note: imported shallow (no upstream commit history), developed forward from here
- `legacy`: previous Omnipha attempt through `0fd1b1e03` (2026-11-27). Not the starting point. Nothing in that branch was booted on the phone.

## Devices

Vanilla v7.3 already contains the SoC tree and two device trees. A device tree does not prove working hardware.

| Source | Model | Origin |
|---|---|---|
| `arch/arm64/boot/dts/qcom/milos.dtsi` | SM7635 / Milos | Linux 7.3 |
| `milos-nothing-asteroids.dts` | Nothing Phone (3a) | Linux 7.3, not boot-tested here |
| `milos-fairphone-fp6.dts` | Fairphone (Gen. 6) | Linux 7.3, not device-tested here |

The Nothing Phone (3a) Pro tree is not in this base. It belonged to the `legacy` attempt.

## Status

Restarted 2026-12-11 from a flat v7.3 import. No Omnipha defconfig, boot image, or device boot on this branch yet.

## Related

- Device file: `phone-second-life`, `devices/mb003/`
- Sister tree: [linux-qualcomm-sm8450](https://github.com/omnipha/linux-qualcomm-sm8450)
- Previous vendor-kernel investigation: [linux-sm7635](https://github.com/omnipha/linux-sm7635)

## Contributing

- Follow the organization-wide [CONTRIBUTING](https://github.com/omnipha/.github/blob/main/CONTRIBUTING.md).
- Sign commits (`git commit -s`), English commit messages.
- Never commit or log secrets.
