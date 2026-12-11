# Hardware & Bring-Up Status — Nothing Phone (3a) Pro (`SM7635` / `A059P`)

Measured status for the Nothing Phone (3a) Pro (`nothing-asteroids-pro`, model `A059P`, Qualcomm `SM7635` / `milos`, unit `mb003`, serial `00181152O003821`, unlocked bootloader, active test slot `b`, untouched stock rollback slot `a`).

## Verified Baseline

- **Date measured:** `2026-12-11`
- **Repository commit:** `2ff9d597bf64` (`omnipha/linux-qualcomm-sm7635`, `main`)
- **Running kernel:** `Linux mb003-mainline 7.3.0-g2ff9d597bf64 #1 SMP PREEMPT Sat Dec 12 10:40:00 UTC 2026 aarch64 GNU/Linux` (Clang 17.0.6 / LLD 17.0.6)
- **Flashed images (slot `b`, verified via `./scripts/verify-sm7635-bootimg.sh` -> `ALL VERIFICATION CHECKS PASSED`):**
  - `boot_b` (`out/dist/boot-signed-tail.img`, `100,663,296` B): `b785be5d884ca29e8cdcc19851d0755b7ccf4127697d3d7369d38b34c2b15643` (`Image.gz`: `b4bbceae7e9ec09f948ea1a8fc956d9c8141f617b3e6292969a4707559a132a2`)
  - `init_boot_b` (`out/dist/init_boot.img`, `1,945,600` B): `83d3c408fe10265c50c720afc1f812d9a3b3abb02fa24bc66788c3a58ae94de4`
  - `vendor_boot_b` (`out/dist/vendor_boot-hybrid.img`, `100,663,296` B, built by [`scripts/sm7635_hybrid_dtb.py`](../../scripts/sm7635_hybrid_dtb.py)): `20106843476d673a61fda185bc391c68a2a1c7201619221c5dc5ffafef400a3c`
  - `dtbo_b` (`out/dist/dtbo-swap-65.img`, `25,165,824` B): `08edc66d670058f11e9a09b0465cdac6fd9b326fdf8fa6e90b831c11711c7844`
- **DTB host checks (`make ... dtbs` from [`scripts/build-sm7635-bootimg.sh`](../../scripts/build-sm7635-bootimg.sh)):**
  - `milos-nothing-asteroids.dtb`: `020f9b7be25af001958febc0ba15efc87e4c86c25553e3c47f8aa1120304ad4a`
  - `milos-fairphone-fp6.dtb`: `c3908fe06eeb9e236923b9081639d7f7d18bb10d42848077750b2397c8f5ad6a`
  - `milos-nothing-asteroids-pro.dtb`: `ad90912271bfed0f761b9adf054e6b6ee024efa321aecef41646aaa05ce4046a`

## Subsystem Matrix (`mb003`, `7.3.0-g2ff9d597bf64`)

| Subsystem | Status | Observed Evidence on `mb003` (`2026-12-11`) |
|---|---|---|
| Boot / ABL (`vendor_boot-hybrid.img`) | Working | Standalone DTBs triggered deterministic `+14-15 s` ABL resets (workbook Sheets 48-57); patching stock Volcano DTB #9 in-place via `scripts/sm7635_hybrid_dtb.py` boots reliably across clean `reboot -f` (`23:02:07 -> 23:02:49 CET`, Sheet 71) |
| USB-C Gadget (`18d1:4ee2`, `usb0` + `ttyGS0`) | Working | `pmiv0104` at SPMI `0-07` (`reg = <0x07 0x00>`) + `eusb2-repeater@fd00` + `88e3000.hsphy` + `a600000.ssusb` (`peripheral`, `high-speed`); host sees `18d1:4ee2` (`cdc_ncm` + `cdc_acm`), `usb0 172.16.42.2/24`, and key-only Dropbear `ssh root@172.16.42.2` succeeds (`2ff9d597bf64`, Sheet 71) |
| Display Console (`simpledrm` / `fbcon`) | Working | `cont-splash@e3940000` (`no-map`) + `/chosen/framebuffer@e3940000` (`1080x2392`, `stride=4320`, `a8r8g8b8`); `/dev/dri/card0`, `/dev/fb0` (`simpledrmdrmfb`), `Console: switching to colour frame buffer device 67x74`, `vtcon1/bind=1` (`/dev/tty0`), `7,709` non-zero glyph bytes in first 64 `/dev/fb0` scanlines (Sheet 71) |
| `pstore` / `ramoops` | Working | `0x81f20000` (`0x400000`, `console-size 0x200000`, `pmsg-size 0x200000`, `mem-type = <1>` unbuffered `MEM_TYPE_NONCACHED`); preserves full `console-ramoops-0` (`47,391` B in Sheet 71, `47,120` B across Gunyah watchdog reset in Sheet 70) |
| Autonomous Fastboot Return (`#8`) | Working | Panic path (`panic=60 oops=panic panic_on_no_udc=1`, Sheets 58-65 -> `+103-104 s` to `18d1:d00d`); initramfs `sm7635_watchdog=600` timer (Sheet 66 -> `18d1:d00d` by `<= +647 s`); `qcom,reboot-reason` `mode-bootloader = <0x02>` (`reboot_modes`: `bootloader recovery`) + direct `/bin/restart2 bootloader` (`<= 10 s` to `18d1:d00d`, Sheet 69); `gunyah_wdt` (`/dev/watchdog0`, `hypervisor:qcom,gh-watchdog`) hard-hang bite recovery (`33 s` round-trip back to `7.3` `18d1:4ee2`, Sheet 70) + `BOOTPARAM_{SOFTLOCKUP,HUNG_TASK}_PANIC=1` |
| Keys (`pmk8550_pon`) | Working | `input0` (`pmic_pwrkey`) and `input1` (`pmic_resin`) bound (note `soc:gpio_key` deferred waiting on `ai_key_default`) |
| SMP (`maxcpus=1` / `qnoc` / Audio / Cameras / WLAN / BT / UFS rootfs) | Untested / Deferred | `initcall_blacklist=qnoc_driver_init maxcpus=1` kept in `DEFAULT_CMDLINE` matching bring-up baseline; NoC, UFS mount, secondary CPUs, cameras (`cci0`/`cci1`), audio, and connectivity remain for follow-up issues |
