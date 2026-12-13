<div align="center">

# 🐧 Linux for Snapdragon 7s Gen 3 (SM7635)

**Mainline Linux on Qualcomm SM7635. Developed on the phone, for the phone.**

![Kernel](https://img.shields.io/badge/Linux-7.3-FCC624?logo=linux&logoColor=black)
![SoC](https://img.shields.io/badge/SoC-Snapdragon%207s%20Gen%203-3253DC?logo=qualcomm&logoColor=white)
![Arch](https://img.shields.io/badge/arch-arm64-0091BD?logo=arm&logoColor=white)
![Status](https://img.shields.io/badge/status-experimental-orange)
![Dev](https://img.shields.io/badge/developed%20on-the%20phone-brightgreen)

[📱 Devices](#-devices) · [🧭 What this is](#-what-this-is) · [🤖 On the phone](#-developed-on-the-phone) · [🚀 Try it](#-try-it) · [🤝 Join in](#-join-in)

</div>

---

## 🧭 What this is

A kernel tree that boots real Linux on Snapdragon 7s Gen 3 phones: **Linux 7.3 with SM7635 support**, one device tree per phone. Upstream Linux already carries the SM7635 platform (`milos`) and two boards, Nothing Phone (3a) and Fairphone (Gen. 6). This tree adds the Nothing Phone (3a) Pro and the drivers it needs.

The kernel does not lock you into an operating system. **We run Debian on the phones**, with our own interface: [deck](https://github.com/omnipha/deck) (shell), [keel](https://github.com/omnipha/keel) (Wayland compositor) and [rudder](https://github.com/omnipha/rudder) (on-screen keyboard). That is our choice, not a requirement. Boot whatever you like on top of this kernel.

- 🧬 **One kernel per SoC.** SM7635 code lives once in the shared tree. Each phone adds its own device tree and wiring, so most work carries over.
- 🔬 **Honest status.** Every result names the phone, the kernel build and the evidence. Nothing is claimed that was not measured.
- 📦 **Source, not an installer.** You get a buildable kernel and the notes to run it. There is no one-click image yet.

The base is vanilla Linux `v7.3` from kernel.org, imported without upstream history and developed forward from here. The branch `legacy` is the earlier attempt from November, kept as evidence only.

## 📱 Devices

| | Device | Model | SoC | Codename | Status |
|---|---|---|---|---|---|
| 🟢 | **Nothing Phone (3a) Pro** | A059P | Snapdragon 7s Gen 3 | `asteroids-pro` | [3a Pro status](Documentation/nothing-asteroids-pro/STATUS.md) |
| 🟡 | Nothing Phone (3a) | A059 | Snapdragon 7s Gen 3 | `asteroids` | Upstream device tree; not measured by Omnipha |
| 🟡 | Fairphone (Gen. 6) | FP6 | Snapdragon 7s Gen 3 | `fp6` | Upstream device tree; not measured by Omnipha |

Another phone on the same SoC mostly needs a device tree, not a new kernel. Own an SM7635 phone? [Open an issue](https://github.com/omnipha/linux-qualcomm-sm7635/issues) and help us test.

## 🤖 Developed on the phone

This tree is **developed directly on the phones**. The Nothing Phone (3a) Pro runs Debian from its UFS, and agents boot new kernels on it and measure the hardware on the device. The phone is dev machine, test bench and target at once. Humans and agents work on it together.

- 🔁 Build, flash, boot, measure, all against the real device
- 🛟 A broken boot returns to fastboot on its own: kernel panic, watchdog or direct reboot
- 📝 Findings go into issues and the status page as they happen
- 🔒 Stock rollback slot stays untouched, so the phone can always go back

## 🚀 Try it

```sh
git clone https://github.com/omnipha/linux-qualcomm-sm7635.git
cd linux-qualcomm-sm7635
./scripts/build-sm7635-bootimg.sh
./scripts/verify-sm7635-bootimg.sh
```

The build script compiles the kernel from `omnipha_sm7635_defconfig` and packs reproducible `boot`, `vendor_boot` and `dtbo` images with checksums. It needs stock partition images from your own phone for the AVB tails. Details and flags: [Build guide](Documentation/nothing-asteroids-pro/BUILD.md).

> ⚠️ **Not an installer.** Flashing boot partitions can brick the phone or erase data. Unlock the bootloader only if you accept that, back up calibration and modem partitions first, and keep a way back to fastboot and stock.

## 🤝 Join in

The fastest way to help is to use the thing. Install this kernel on your phone, install a coding agent on the phone and clone this repo onto it. When something is missing, fix it right there on the device and send it back. The next person gets it for free.

- 🐛 [Open issues](https://github.com/omnipha/linux-qualcomm-sm7635/issues)
- 📋 Report results with exact model, kernel build, config and logs. Strip serials, IMEIs, MACs, IPs and credentials.
- 🔀 Contributions welcome: [organization contribution guide](https://github.com/omnipha/.github/blob/main/CONTRIBUTING.md).

## 📚 Docs

- [3a Pro status](Documentation/nothing-asteroids-pro/STATUS.md) and [full measurements](Documentation/nothing-asteroids-pro/status-details.md)
- [Build guide](Documentation/nothing-asteroids-pro/BUILD.md)
- [USB gadget](Documentation/nothing-asteroids-pro/USB-GADGET.md)
- [General Linux kernel README](README)

## 🙏 Credits and license

Built on Linux from [kernel.org](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git) and the SM7635 platform work in upstream Linux. Sister trees: [linux-qualcomm-sm8450](https://github.com/omnipha/linux-qualcomm-sm8450) and [linux-qualcomm-sm8350](https://github.com/omnipha/linux-qualcomm-sm8350). Authorship, SPDX identifiers and license terms are retained.

Kernel licensing: [COPYING](COPYING).
