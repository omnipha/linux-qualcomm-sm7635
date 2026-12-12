# Hardware & Bring-Up Status — Nothing Phone (3a) Pro (`SM7635` / `A059P`)

Measured status for the Nothing Phone (3a) Pro (`nothing-asteroids-pro`, model `A059P`, Qualcomm `SM7635` / `milos`, unit `mb003`, serial `00181152O003821`, unlocked bootloader, active test slot `b`, untouched stock rollback slot `a`).

## Verified Baseline

- **Date measured:** `2026-12-12`
- **Repository commit:** `818d1472f448` (`omnipha/linux-qualcomm-sm7635`, `main`)
- **Running kernel:** `Linux mb003-mainline 7.3.0-g818d1472f448 #1 SMP PREEMPT Sat Dec 12 10:40:00 UTC 2026 aarch64 GNU/Linux` (Clang 17.0.6 / LLD 17.0.6)
- **Flashed images (slot `b`, verified via `./scripts/verify-sm7635-bootimg.sh` -> `ALL VERIFICATION CHECKS PASSED`):**
  - `boot_b` (`out/dist/boot-signed-tail.img`, `100,663,296` B): `55808b068fc3fbd62d621b6d59756607447b86e8f28fa6e7a529bf91a2f3467b` (`Image.gz`: `5d46a7e4a81dd99a42e6beb90ba0014905d15c0d2ff43ed611505e2d4f96a1db`)
  - `init_boot_b` (`out/dist/init_boot.img`): `e43deb69f413152d0755e4b74d6813bfa459de0ca90a82ac08726924240eee04`
  - `vendor_boot_b` (`out/dist/vendor_boot-hybrid.img`, `100,663,296` B, built by [`scripts/sm7635_hybrid_dtb.py`](../../scripts/sm7635_hybrid_dtb.py)): `059159a9281af1e86472670300e325af8f5ab3e09a50fb77d48c6f3b5b1ae787`
  - `dtbo_b` (`out/dist/dtbo-swap-65.img`, `25,165,824` B): `08edc66d670058f11e9a09b0465cdac6fd9b326fdf8fa6e90b831c11711c7844`
- **DTB host checks (`make ... dtbs` from [`scripts/build-sm7635-bootimg.sh`](../../scripts/build-sm7635-bootimg.sh)):**
  - `milos-nothing-asteroids.dtb`: `020f9b7be25af001958febc0ba15efc87e4c86c25553e3c47f8aa1120304ad4a`
  - `milos-fairphone-fp6.dtb`: `c3908fe06eeb9e236923b9081639d7f7d18bb10d42848077750b2397c8f5ad6a`
  - `milos-nothing-asteroids-pro.dtb`: `ad90912271bfed0f761b9adf054e6b6ee024efa321aecef41646aaa05ce4046a`

## Subsystem Matrix (`mb003`, `7.3.0-g818d1472f448`)

| Subsystem | Status | Observed Evidence on `mb003` (`2026-12-12`) |
|---|---|---|
| Boot / ABL (`vendor_boot-hybrid.img`) | Working | Standalone DTBs triggered deterministic `+14-15 s` ABL resets (workbook Sheets 48-57); patching stock Volcano DTB #9 in-place via `scripts/sm7635_hybrid_dtb.py` boots reliably across `fastboot reboot` (`+31 s`) and `reboot -f` (`+38 s`, Sheet 82) |
| USB-C Gadget (`18d1:4ee2`, `usb0` + `ttyGS0`) | Working | `pmiv0104` at SPMI `0-07` (`reg = <0x07 0x00>`) + `eusb2-repeater@fd00` + `88e3000.hsphy` + `a600000.ssusb` (`peripheral`, `high-speed`); host sees `18d1:4ee2` (`cdc_ncm` + `cdc_acm`), `usb0 172.16.42.2/24`, and key-only Dropbear `ssh root@172.16.42.2` succeeds (`7.3.0-g818d1472f448`, Sheet 82) |
| Display Panel & Console (`msm_dpu` + `rm69220` + `fbcon`) | Working (`#10`) | Cold boot binds `msm_dpu ae01000.display-controller` -> `ae94000.dsi` (`nothing,asteroids-pro-rm69220`, DSC 1.1 `dsc_version_minor = 1`, `MIPI_DSI_FMT_RGB101010`), `# CONFIG_LOGO is not set` (`vc_top=0`), `fb0: msmdrmfb` (`1080x2392`, `stride=4320`, `blank=0` at boot), `vtcon1/bind=1` (`74 67`), `enc0` `underrun: 0` (`INTF_MODE_VIDEO`), `dsi0_ctrl 0x8 = 0x1010`; owner photo confirmed zero streaks & full-panel fill (`88f8302ad`); `/dev/vcs1` verified real kernel log (`rows 01..60`), 67-col `/etc/motd` (`62..71`), `usb0`/prompt (`72..74`) across `reboot -f`; backlight `/sys/class/backlight/ae94000.dsi.0` (`max=4095`) live across `512`/`2048`/`3515` (Sheets 80-82) |
| `pstore` / `ramoops` | Working | `0x81f20000` (`0x400000`, `console-size 0x200000`, `pmsg-size 0x200000`, `mem-type = <1>` unbuffered `MEM_TYPE_NONCACHED`); preserves full `console-ramoops-0` (`546,869` B across hung-task panic in Sheet 74->75, `47,391` B in Sheet 71) |
| Autonomous Fastboot Return (`#8`) | Working | Panic path (`panic=60 oops=panic panic_on_no_udc=1`, Sheets 58-65 -> `+103-104 s` to `18d1:d00d`); initramfs `sm7635_watchdog=600` timer (Sheet 66 -> `18d1:d00d` by `<= +647 s`); `qcom,reboot-reason` `mode-bootloader = <0x02>` (`reboot_modes`: `bootloader recovery`) + direct `/bin/restart2 bootloader` (`<= 10 s` to `18d1:d00d`, Sheet 69); `gunyah_wdt` (`/dev/watchdog0`, `hypervisor:qcom,gh-watchdog`) hard-hang bite recovery (`33 s` round-trip back to `7.3` `18d1:4ee2`, Sheet 70) + `BOOTPARAM_{SOFTLOCKUP,HUNG_TASK}_PANIC=1` |
| Keys (`pmk8550_pon`) | Working | `input0` (`pmic_pwrkey`) and `input1` (`pmic_resin`) bound (note `soc:gpio_key` deferred waiting on `ai_key_default`) |
| `qnoc-milos` (`mmss_noc`) | Working | `CONFIG_INTERCONNECT_QCOM_MILOS=y` + NoC `skip_qos_config` (`reg` omitted) satisfies display DMA bandwidth across `mmss_noc` without SMMU faults (Sheet 76) |
| Adreno GPU (`#13`) / WLAN (`#11`) / UFS & `maxcpus=1` (`#12`) | Open / Untested | `/soc/qcom,kgsl-3d0@3d00000` (`could not parse qcom,chipid: -22`, `#13`); `wlan0` (`#11`); persistent `userdata` UFS rootfs & `maxcpus=1` removal (`#12`); cameras/audio deferred |
