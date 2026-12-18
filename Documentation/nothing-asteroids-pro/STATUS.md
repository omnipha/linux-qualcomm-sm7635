<div align="center">

# 📱 Nothing Phone (3a) Pro · `asteroids-pro`

![Model](https://img.shields.io/badge/model-A059P-000000)
![SoC](https://img.shields.io/badge/SoC-Snapdragon%207s%20Gen%203%20(SM7635)-325EA8)
![State](https://img.shields.io/badge/state-mostly%20working-brightgreen)
![Units](https://img.shields.io/badge/measured%20on-1%20unit-lightgrey)

[⬅ Back to overview](../../README.md) · [🔬 Full measurements](status-details.md) · [🛠️ Build](BUILD.md) · [🔌 USB gadget](USB-GADGET.md)

</div>

✅ works · 🟡 partial · ⚪ not measured · 🔴 blocked

Measured on one unit (`mb003`), latest measurements on `7.3.0-g474419aa0625` (`main` `474419aa0625`) over `#1`–`#59` baseline. Results do not transfer to other units or models.

## 🧱 Core

| | Area | State | Open |
|---|---|---|---|
| ✅ | Boot, storage | Boots hybrid DTB, UFS, Debian rootfs persists | |
| 🟡 | Mainline DT | Hybrid DTB works; standalone DTB resets ABL, DTS lags script | [#46](https://github.com/omnipha/linux-qualcomm-sm7635/issues/46) |
| ✅ | Fastboot return | Panic, watchdog, direct reboot | |
| ✅ | CPU, thermal, bwmon | 8 CPUs, 3 cpufreq policies, 44 thermal zones, LLCC bwmon | |
| ✅ | Crash logs, TRNG | `pstore` / `ramoops`, `qcom_rng` hardware TRNG | |
| ✅ | Compute DSP | CDSP PAS `remoteproc2`, `/dev/fastrpc-cdsp` | |
| 🟡 | System suspend | `s2idle` + `deep` pass (`apss` + `cx-ret`); runtime PM `usb30_prim_gdsc`/`ufs_phy_gdsc` collapse | [#44](https://github.com/omnipha/linux-qualcomm-sm7635/issues/44) |

## 🖥️ Display and input

| | Area | State | Open |
|---|---|---|---|
| ✅ | Display | 1080×2392, 120 Hz, `rm69220`; `keel` GLES2 compositing, `deck`/`rudder` intentionally CPU-rendered (GTK3 Cairo) | [#59](https://github.com/omnipha/linux-qualcomm-sm7635/issues/59) |
| ✅ | Touch | FocalTech FTS SPI, `input2`, physical multi-touch verified | |
| ✅ | GPU | Adreno A810 (`freedreno` ES 3.2); `keel` + GTK4 on GPU, shell (`deck`/`rudder`) stays GTK3 Cairo CPU | [#59](https://github.com/omnipha/linux-qualcomm-sm7635/issues/59) |
| ✅ | Keys | Power, volume down/up, Essential/AI key | |
| 🟡 | Haptics | `rt6010-haptics` `8-005f` (`f0=167.5 Hz`), `FF_RUMBLE` ioctl ok; owner feel untested | [#47](https://github.com/omnipha/linux-qualcomm-sm7635/issues/47) |
| 🔴 | Fingerprint | `goodix_fp` wrapper bound; SPI capture blocked on TZ TA | [#48](https://github.com/omnipha/linux-qualcomm-sm7635/issues/48) |

## 📡 Connectivity

| | Area | State | Open |
|---|---|---|---|
| ✅ | Wi-Fi | WCN6750 (`ath11k_ahb`), cold-boot NetworkManager `wlan0` | |
| ✅ | Bluetooth | WCN6750 (`ttyHS0`), `hci0` UP, LE/BR-EDR scan verified | |
| 🟡 | USB Type-C | Gadget (`usb0`, `ttyGS0`), UCSI, FSA4480 work; host (OTG) untested | [#49](https://github.com/omnipha/linux-qualcomm-sm7635/issues/49) |
| 🟡 | Modem, IPA | MPSS + `rmnet_ipa0` up, IMEI via QRTR; no SIM tested | [#50](https://github.com/omnipha/linux-qualcomm-sm7635/issues/50) |
| 🟡 | GPS, GNSS | `sm7635-gnss` + `gpsd` stream 1 Hz NMEA over QMI LOC; indoor `0` SV, outdoor fix untested | [#51](https://github.com/omnipha/linux-qualcomm-sm7635/issues/51) |
| 🟡 | NFC | `st_nci_i2c` raw NCI v2.0 `DEV_UP` + `START_POLL` pass; tag tap untested | [#52](https://github.com/omnipha/linux-qualcomm-sm7635/issues/52) |

## 🔊 Media and sensors

| | Area | State | Open |
|---|---|---|---|
| ✅ | Speakers, mics | ADSP + dual TFA9873 speakers + WCD9378 3-ADC capture | |
| 🟡 | Earpiece, headset | `MultiMedia3` EAR path (`hw:0,2`) + MBHC jack controls/`input6` pass; physical plug/acoustic open | [#53](https://github.com/omnipha/linux-qualcomm-sm7635/issues/53) |
| ✅ | Video codec | `qcom-iris` H.264/HEVC hardware encode and decode | |
| ✅ | Flash, glyph LEDs | `pm7550` flash/torch + `aw20036` 36 glyph LEDs | |
| ✅ | Cameras | 50MP main/tele/front + 8MP UW raw RDI, 2 VCMs, 4 EEPROMs | |
| 🟡 | Camera ISP, apps | `libcamera` `0.7.1` `simple` raw capture verified (4/4); SoftISP (`system_heap`)/`v4l2-flash` reboot pending | [#54](https://github.com/omnipha/linux-qualcomm-sm7635/issues/54) |
| ✅ | Battery, charger | `qcom-battmgr`, charging, `spmi-adc5-gen3` 24/27 channels | |
| ✅ | Sensors | ADSP `hexagonrpcd` + `libssc` + `iio-sensor-proxy` (`accel`, `gyro`, `mag`, `ALS`, `prox`) | |

## 🔗 Evidence

[Full measurements](status-details.md) · [Build](BUILD.md) · [USB gadget](USB-GADGET.md) · [Open issues](https://github.com/omnipha/linux-qualcomm-sm7635/issues)

Firmware comes from the device's own partitions and the Linux firmware archive. Not an installer: flashing can brick the phone or erase data.
