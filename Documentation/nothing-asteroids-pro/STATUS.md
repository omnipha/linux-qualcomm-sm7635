<div align="center">

# 📱 Nothing Phone (3a) Pro · `asteroids-pro`

![Model](https://img.shields.io/badge/model-A059P-000000)
![SoC](https://img.shields.io/badge/SoC-Snapdragon%207s%20Gen%203%20(SM7635)-325EA8)
![State](https://img.shields.io/badge/state-mostly%20working-brightgreen)
![Units](https://img.shields.io/badge/measured%20on-1%20unit-lightgrey)

[⬅ Back to overview](../../README.md) · [🔬 Full measurements](status-details.md) · [🛠️ Build](BUILD.md) · [🔌 USB gadget](USB-GADGET.md)

</div>

✅ works · 🟡 partial · ⚪ not measured · 🔴 blocked

Measured on one unit, kernel `7.3.0-g3b2ad938dcb8-dirty` and earlier. Results do not transfer to other units or models.

## 🧱 Core

| | Area | State | Open |
|---|---|---|---|
| ✅ | Boot, storage | Boots hybrid DTB, UFS, Debian rootfs persists | |
| ✅ | Fastboot return | Panic, watchdog, direct reboot | |
| ✅ | CPU frequency | 8 CPUs, 3 cpufreq policies | |
| ✅ | Crash logs | `pstore` / `ramoops` | |

## 🖥️ Display and input

| | Area | State | Open |
|---|---|---|---|
| ✅ | Display | 1080×2392, 120 Hz, framebuffer and deck session | Owner photo |
| 🟡 | Touch | FocalTech driver binds, `event2` | Finger-tap test |
| ✅ | GPU | Adreno A810, GMU and freedreno GLES2 | |
| ✅ | Keys | Power and volume | |

## 📡 Connectivity

| | Area | State | Open |
|---|---|---|---|
| ✅ | Wi-Fi | WCN6750, cold-boot NetworkManager reconnect | |
| ✅ | Bluetooth | WCN6750, `hci0` up | |
| ✅ | USB | Gadget networking, serial, SSH | |
| ⚪ | Modem, GPS, NFC | Not measured | |

## 🔊 Media and sensors

| | Area | State | Open |
|---|---|---|---|
| 🟡 | Audio | ADSP + dual TFA9873 speakers, cold boot | Ear test |
| ✅ | Rear ultrawide | IMX355 raw capture | Other cameras |
| ✅ | Battery, charger | `qcom-battmgr`, charging and thermal | |
| ⚪ | Sensors | Not measured | |

## 🔗 Evidence

[Full measurements](status-details.md) · [Build](BUILD.md) · [USB gadget](USB-GADGET.md) · [Open issues](https://github.com/omnipha/linux-qualcomm-sm7635/issues)

Firmware comes from the device's own partitions and the Linux firmware archive. Not an installer: flashing can brick the phone or erase data.
