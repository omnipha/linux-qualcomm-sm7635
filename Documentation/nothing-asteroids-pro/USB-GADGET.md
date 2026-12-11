# USB-C Gadget Console, SSH, and Bootloader Recovery — Nothing Phone (3a) Pro (`SM7635`)

This document covers the USB-C composite gadget (`usb0` network + `ttyGS0` serial console), framebuffer console, and autonomous bootloader return path built into the `mb003` bring-up initramfs.

## 1. Kernel & Device Tree Configuration

- **`omnipha_sm7635_defconfig`:** Built-in (`=y`) DWC3 (`CONFIG_USB_DWC3`, `CONFIG_USB_DWC3_DUAL_ROLE`, `CONFIG_USB_DWC3_QCOM`), SNPS eUSB2 PHY (`CONFIG_PHY_SNPS_EUSB2`), PMIV0104 eUSB2 repeater (`CONFIG_PHY_QCOM_EUSB2_REPEATER`), ConfigFS (`CONFIG_CONFIGFS_FS`, `CONFIG_USB_CONFIGFS`), ACM console (`CONFIG_USB_CONFIGFS_ACM`, `CONFIG_U_SERIAL_CONSOLE`), NCM/ECM/RNDIS (`CONFIG_USB_CONFIGFS_NCM`, `CONFIG_USB_CONFIGFS_ECM`, `CONFIG_USB_CONFIGFS_RNDIS`), SimpleDRM + `fbcon` (`CONFIG_DRM_SIMPLEDRM`, `CONFIG_FRAMEBUFFER_CONSOLE`, `CONFIG_FONT_TER16x32`), `pstore`/`ramoops`, and `nvmem-reboot-mode`.
- **`milos-nothing-asteroids-pro.dts`:**
  - Forces `&usb_1` to `dr_mode = "peripheral"` and `maximum-speed = "high-speed"` (deleting `usb-role-switch`) so DWC3 initializes immediately in initramfs without waiting for ADSP/`pmic-glink`.
  - Applies stock `live-fdt.dts` tuning on `&pmiv0104_eusb2_repeater`.
  - Exposes `framebuffer0` (`simple-framebuffer`, `1080x2392`, `a8r8g8b8`, `0xe3940000`) and reserves `cont_splash_mem` (`0x2b00000`, `no-map`).

## 2. Composite Gadget (`gadget-setup.sh`)

[`gadget-setup.sh`](gadget-setup.sh) mounts `configfs` and binds `sm7635` (`18d1:4ee2`, manufacturer `omnipha`) to `a600000.usb`:

- **`ncm.usb0`** (default; override via `gadget_net=ecm` or `gadget_net=rndis`): exposes `usb0` configured with `172.16.42.2/24`.
- **`acm.usb0`** (`console=1`): allocates `/dev/ttyGS0` and replays kernel `printk` output to `/dev/ttyACM0` on the host.

## 3. SSH and Serial Access from Host

When `18d1:4ee2` (`omnipha`, `cdc_ncm`) appears on the host, the host udev rule (`/etc/udev/rules.d/90-omnipha-usb-net.rules` -> `/usr/local/sbin/omnipha-usb-addr`) automatically configures `172.16.42.1/24` on the host USB network interface. If configuring manually:

```sh
sudo ip link set <iface> up
sudo ip addr replace 172.16.42.1/24 dev <iface>
```

Connect key-only over SSH as `root` (Dropbear runs with password auth disabled at compile time and runtime):

```sh
ssh -i ~/.ssh/id_ed25519 root@172.16.42.2
```

Serial console (when `cdc_acm` binds):

```sh
picocom -b 115200 /dev/ttyACM0
```

## 4. Watchdog and Autonomous Bootloader Return

[`initramfs-init`](initramfs-init) arms a 150 s watchdog (`sm7635_watchdog=<sec>` cmdline override, `0` disables) that invokes `/sbin/reboot-bootloader` ([`reboot-fastboot`](reboot-fastboot)) unless `/run/keep` is touched.

`reboot-fastboot` programs `mode-bootloader = <0x02>` into PMK8550 SDAM `sdam@7100` (`reboot-reason@48`, `0x7148`):

1. Primary: `/bin/restart2 bootloader` (`LINUX_REBOOT_CMD_RESTART2`) via `nvmem-reboot-mode` reboot notifier.
2. Fallback: `panic=2` + guarded `sysrq c` triggering `nvmem_reboot_mode_panic()` in `drivers/power/reset/nvmem-reboot-mode.c`.
