# Hardware & Bring-Up Status — Nothing Phone (3a) Pro (`SM7635` / `A059P`)

Measured status for the Nothing Phone (3a) Pro (`nothing-asteroids-pro`, model `A059P`, Qualcomm `SM7635` / `milos`, unit `mb003`, serial `00181152O003821`).

## Baseline

- **Target:** Nothing Phone (3a) Pro (`A059P`)
- **Kernel base:** Linux `7.3.0` (`main`)
- **Date:** `2026-12-11`
- **Host build verification (`omnipha_sm7635_defconfig`):**
  - `make ARCH=arm64 LLVM=1 omnipha_sm7635_defconfig Image.gz dtbs` succeeded (Clang 17.0.6 / LLD 17.0.6).
  - `milos-nothing-asteroids.dtb` SHA-256: `020f9b7be25af001958febc0ba15efc87e4c86c25553e3c47f8aa1120304ad4a` (byte-identical to vanilla v7.3).
  - `milos-fairphone-fp6.dtb` SHA-256: `c3908fe06eeb9e236923b9081639d7f7d18bb10d42848077750b2397c8f5ad6a` (byte-identical to vanilla v7.3).
  - `milos-nothing-asteroids-pro.dtb` SHA-256: `c3881fb9f22c050e634f2866c415c1ecb019400842b0a5843167055307b91eb6`.
  - `CHECK_DTBS=1` (`dt-validate`) exited 0 with only the two expected `qcom.yaml` diagnostics for ABL-required `qcom,board-id` (`[[11, 0]]`) and `qcom,msm-id` (`[[640, 65536], [641, 65536], [636, 65536]]`).
- **Device boot status on Linux 7.3:** untested

## Subsystem Matrix (`mb003`, Linux 7.3)

| Subsystem | Status | Notes |
|---|---|---|
| Boot / ABL / UFS | untested | Target DTB includes stock `qcom,msm-id` and `qcom,board-id` from `live-fdt.dts` |
| USB-C Gadget (`1d6b:0104`, `usb0` + `ttyGS0`) | untested | DWC3 forced to `peripheral` / `high-speed` with stock eUSB2 repeater tuning |
| Display Console (`simple-framebuffer` / `simpledrm`) | untested | `1080x2392` `a8r8g8b8` at `0xe3940000` (`splash_region`) |
| `pstore` / `ramoops` | untested | `0x81f20000` (`0x400000`, `console-size 0x200000`, `pmsg-size 0x200000`) |
| Reboot-mode (`nvmem-reboot-mode`) | untested | `pmk8550_sdam_2` `0x7148` (`mode-bootloader = <0x02>`) |
| Keys / Power (`pmk8550_pon`, `gpio-keys`) | untested | Inherited from `milos-nothing-asteroids.dts` |
| WLAN / Bluetooth / Audio / Cameras / Sensors | untested | Not enabled or not tested on hardware |
