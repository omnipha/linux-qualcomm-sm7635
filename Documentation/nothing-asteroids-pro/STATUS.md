# Hardware & Bring-Up Status — Nothing Phone (3a) Pro (`SM7635` / `A059P`)

Measured status for the Nothing Phone (3a) Pro (`nothing-asteroids-pro`, model `A059P`, Qualcomm `SM7635` / `milos`, unit `mb003`, serial `00181152O003821`, unlocked bootloader, active test slot `b`, untouched stock rollback slot `a`).

## Verified Baseline

- **Date measured:** `2026-12-12`
- **Repository commit:** `d90fa96182b2` (`omnipha/linux-qualcomm-sm7635`, `main`)
- **Running kernel:** `Linux mb003-mainline 7.3.0-gd90fa96182b2 #1 SMP PREEMPT Sat Dec 12 10:40:00 UTC 2026 aarch64 Linux` (Clang 17.0.6 / LLD 17.0.6)
- **Flashed images (slot `b`, verified via `./scripts/verify-sm7635-bootimg.sh` -> `ALL VERIFICATION CHECKS PASSED`):**
  - `boot_b` (`out/dist/boot-signed-tail.img`, `100,663,296` B): `184cd095de785e61e83264d54ace82e3159c0b92a7fe16753fe470dff2094236` (`Image.gz`: `ffbdd4485839c170a7e4a3dcf56b6b3cb77400e94b528124f4f23688365e7810`)
  - `init_boot_b` (`out/dist/init_boot.img`): `ebe8f1e9f5b0940fa69bf4aa19135e5f945146ffae73d7cfe395cd7616dbc6e6`
  - `vendor_boot_b` (`out/dist/vendor_boot-hybrid.img`, `100,663,296` B, built by [`scripts/sm7635_hybrid_dtb.py`](../../scripts/sm7635_hybrid_dtb.py)): `928466a8cafe94d87629f1a6046b3368fee15268b24f3714e1b2a9889e9a17b3`
  - `dtbo_b` (`out/dist/dtbo-swap-65.img`, `25,165,824` B): `08edc66d670058f11e9a09b0465cdac6fd9b326fdf8fa6e90b831c11711c7844`
- **DTB host check (`milos-nothing-asteroids-pro.dtb`):** `5b862c30f049ef13e89986202c835ed612a047d008e520c96b5c201806afd0bb`

## Subsystem Matrix (`mb003`, `7.3.0-gd90fa96182b2`)

| Subsystem | Status | Observed Evidence on `mb003` (`2026-12-12`) |
|---|---|---|
| Boot / ABL (`vendor_boot-hybrid.img`) | Working | Standalone DTBs triggered deterministic `+14-15 s` ABL resets (workbook Sheets 48-57); patching stock Volcano DTB #9 in-place via `scripts/sm7635_hybrid_dtb.py` boots reliably across `fastboot reboot` (`+31 s`) and `reboot -f` (`+38 s`, Sheet 82) |
| USB-C Gadget (`18d1:4ee2`, `usb0` + `ttyGS0`) | Working | `pmiv0104` at SPMI `0-07` (`reg = <0x07 0x00>`) + `eusb2-repeater@fd00` + `88e3000.hsphy` + `a600000.ssusb` (`peripheral`, `high-speed`); host sees `18d1:4ee2` (`cdc_ncm` + `cdc_acm`), `usb0 172.16.42.2/24`, and key-only Dropbear `ssh root@172.16.42.2` succeeds (`7.3.0-g818d1472f448`, Sheet 82) |
| Display Panel & Console (`msm_dpu` + `rm69220` + `fbcon`) | Working (`#10`) | Cold boot binds `msm_dpu ae01000.display-controller` -> `ae94000.dsi` (`nothing,asteroids-pro-rm69220`, DSC 1.1 `dsc_version_minor = 1`, `MIPI_DSI_FMT_RGB101010`), `# CONFIG_LOGO is not set` (`vc_top=0`), `fb0: msmdrmfb` (`1080x2392`, `stride=4320`, `blank=0` at boot), `vtcon1/bind=1` (`74 67`), `enc0` `underrun: 0` (`INTF_MODE_VIDEO`), `dsi0_ctrl 0x8 = 0x1010`; owner photo confirmed zero streaks & full-panel fill (`88f8302ad`); `/dev/vcs1` verified real kernel log (`rows 01..60`), 67-col `/etc/motd` (`62..71`), `usb0`/prompt (`72..74`) across `reboot -f`; backlight `/sys/class/backlight/ae94000.dsi.0` (`max=4095`) live across `512`/`2048`/`3515` (Sheets 80-82) |
| `pstore` / `ramoops` | Working | `0x81f20000` (`0x400000`, `console-size 0x200000`, `pmsg-size 0x200000`, `mem-type = <1>` unbuffered `MEM_TYPE_NONCACHED`); preserves full `console-ramoops-0` (`546,869` B across hung-task panic in Sheet 74->75, `47,391` B in Sheet 71) |
| Autonomous Fastboot Return (`#8`) | Working | Panic path (`panic=60 oops=panic panic_on_no_udc=1`, Sheets 58-65 -> `+103-104 s` to `18d1:d00d`); initramfs `sm7635_watchdog=600` timer (Sheet 66 -> `18d1:d00d` by `<= +647 s`); `qcom,reboot-reason` `mode-bootloader = <0x02>` (`reboot_modes`: `bootloader recovery`) + direct `/bin/restart2 bootloader` (`<= 10 s` to `18d1:d00d`, Sheet 69); `gunyah_wdt` (`/dev/watchdog0`, `hypervisor:qcom,gh-watchdog`) hard-hang bite recovery (`33 s` round-trip back to `7.3` `18d1:4ee2`, Sheet 70) + `BOOTPARAM_{SOFTLOCKUP,HUNG_TASK}_PANIC=1` |
| Keys (`pmk8550_pon`) | Working | `input0` (`pmic_pwrkey`) and `input1` (`pmic_resin`) bound (note `soc:gpio_key` deferred waiting on `ai_key_default`) |
| `qnoc-milos` (`mmss_noc`) | Working | `CONFIG_INTERCONNECT_QCOM_MILOS=y` + NoC `skip_qos_config` (`reg` omitted) satisfies display DMA bandwidth across `mmss_noc` without SMMU faults (Sheet 76) |
| UFS Storage (`1d84000.ufshc`) | Working | `qcom,milos-ufshc` + `qcom,milos-qmp-ufs-phy` + `qcom-ice v3.2.2` (`vreg_l12b` 2.952V, `pmr735b` `vreg_l4f` 1.7-1.95V); enumerates `SKhynix H9QT1GGCN6X147 A003` (`/dev/sda`..`/dev/sdf`, `sda13 userdata`, `sde35 modem_b` read-only `vfat`, `608c5c495` Sheet 83) |
| WLAN (`WCN6750` / `ath11k_ahb`) | Working (`#11`) | `remoteproc_wpss` (`8a00000.remoteproc`, `qcom,milos-wpss-pas`, `qcom,smp2p-wpss`, `pm3001a-s1j` 2.2V) boots `qca6750/wpss.mdt` from read-only `modem_b` via `pd-mapper` + `tqftpserv`; `ath11k 17110040.wifi` registers `phy0` + `wlan0`; `iw scan` (11 BSSs), WPA2-PSK HE-MCS 5 (`192.168.178.186/24`), `ping`, and key-only SSH over `wlan0` verified (`ef3c1d79e669` Sheet 84) |
| SMP & CPUfreq (All 8 CPUs) | Working (`#12`) | `maxcpus=1` removed (`2f819ca97`, Sheet 85); `smp: Brought up 1 node, 8 CPUs`, `online = 0-7`; `qcom-cpufreq-hw` active across `policy0` (`0-3` @ `1.80 GHz`), `policy4` (`4-6` @ `2.40 GHz`), `policy7` (`7` @ `2.50 GHz`) |
| Persistent Rootfs (`userdata` `/dev/sda13`) | Working (`#12`) | `ext4` rootfs (`220.3G`, UUID `874748ee-de38-405a-8d1b-7e7325177af3`) mounted `rw` in `initramfs-init` + module/helper sync -> `switch_root` to `/sbin/omnipha-root-init` (`d90fa96182b2`, Sheet 86); `PID 1` `/bin/busybox init`; Dropbear host key & test file hashes verified identical across `reboot -f` (`+12 s`); `sm7635_watchdog=600` preserved across `switch_root` |
| Adreno GPU (`#13`) | Open / Untested | `/soc/qcom,kgsl-3d0@3d00000` (`could not parse qcom,chipid: -22`, `#13`); cameras/audio deferred |
