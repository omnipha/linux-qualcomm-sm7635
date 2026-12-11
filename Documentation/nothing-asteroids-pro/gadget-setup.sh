#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
#
# Configure and bind USB-C composite gadget (acm.usb0 -> /dev/ttyGS0 +
# ncm.usb0/ecm.usb0/rndis.usb0 -> usb0) for Nothing Phone (3a) Pro (SM7635).
#
# Overrides (precedence: CLI arg, env var, /proc/cmdline, default):
#   $1 / GADGET_NET / gadget_net=<ncm|ecm|rndis>   (default: ncm)
#   GADGET_IP / gadget_ip=<cidr|none>             (default: 172.16.42.2/24)
#   GADGET_UDC                                    (default: a600000.usb)

set -eu

mount_if_needed() {
	fstype="$1"
	target="$2"
	[ -d "$target" ] || mkdir -p "$target"
	if [ -r /proc/mounts ] && grep -q " $target " /proc/mounts; then
		return 0
	fi
	mount -t "$fstype" "$fstype" "$target"
}

mount_if_needed proc /proc
mount_if_needed sysfs /sys
mount_if_needed devtmpfs /dev || true
mount_if_needed configfs /sys/kernel/config

CMDLINE_NET=""
CMDLINE_IP=""
if [ -r /proc/cmdline ]; then
	for arg in $(cat /proc/cmdline); do
		case "$arg" in
			gadget_net=*) CMDLINE_NET="${arg#gadget_net=}" ;;
			gadget_ip=*) CMDLINE_IP="${arg#gadget_ip=}" ;;
		esac
	done
fi

NET_FUNC="${1:-${GADGET_NET:-${CMDLINE_NET:-ncm}}}"
GADGET_IP="${GADGET_IP:-${CMDLINE_IP:-172.16.42.2/24}}"
PREFERRED_UDC="${GADGET_UDC:-a600000.usb}"
GADGET_NAME="${GADGET_NAME:-sm7635}"
DEV_MAC="${DEV_MAC:-02:00:00:76:35:01}"
HOST_MAC="${HOST_MAC:-02:00:00:76:35:02}"
UDC_TIMEOUT_S="${UDC_TIMEOUT_S:-10}"

case "$NET_FUNC" in
	ncm|ecm|rndis) ;;
	*)
		echo "gadget-setup: unsupported gadget_net='$NET_FUNC' (use ncm, ecm, or rndis)" >&2
		exit 1
		;;
esac

CONFIGFS_GADGET="/sys/kernel/config/usb_gadget"
if [ ! -d "$CONFIGFS_GADGET" ]; then
	echo "gadget-setup: configfs usb_gadget not available under $CONFIGFS_GADGET" >&2
	exit 1
fi

UDC=""
waited=0
while [ "$waited" -le "$UDC_TIMEOUT_S" ]; do
	if [ -e "/sys/class/udc/$PREFERRED_UDC" ]; then
		UDC="$PREFERRED_UDC"
		break
	fi
	for entry in /sys/class/udc/*; do
		if [ -e "$entry" ]; then
			UDC="${entry##*/}"
			break 2
		fi
	done
	if [ "$waited" -lt "$UDC_TIMEOUT_S" ]; then
		sleep 1
	fi
	waited=$((waited + 1))
done

if [ -z "$UDC" ]; then
	echo "gadget-setup: no UDC appeared under /sys/class/udc within ${UDC_TIMEOUT_S}s" >&2
	exit 1
fi

GADGET_DIR="$CONFIGFS_GADGET/$GADGET_NAME"
mkdir -p "$GADGET_DIR"

if [ -s "$GADGET_DIR/UDC" ]; then
	CURRENT_UDC="$(cat "$GADGET_DIR/UDC" 2>/dev/null || true)"
	if [ -n "$CURRENT_UDC" ]; then
		echo "gadget-setup: $GADGET_NAME already bound to $CURRENT_UDC"
		exit 0
	fi
fi

# Identity matches host udev rule (18d1:4ee2, manufacturer=omnipha) for automatic
# host-side 172.16.42.1/24 assignment on cdc_ncm.
echo 0x18d1 > "$GADGET_DIR/idVendor"
echo 0x4ee2 > "$GADGET_DIR/idProduct"
echo 0x0100 > "$GADGET_DIR/bcdDevice"
echo 0x0200 > "$GADGET_DIR/bcdUSB"
echo 0xef > "$GADGET_DIR/bDeviceClass"
echo 0x02 > "$GADGET_DIR/bDeviceSubClass"
echo 0x01 > "$GADGET_DIR/bDeviceProtocol"

SERIAL="A059P-0001"
if [ -r /sys/devices/soc0/serial_number ]; then
	SOC_SERIAL="$(cat /sys/devices/soc0/serial_number 2>/dev/null || true)"
	if [ -n "$SOC_SERIAL" ]; then
		SERIAL="$SOC_SERIAL"
	fi
fi

mkdir -p "$GADGET_DIR/strings/0x409"
echo "$SERIAL" > "$GADGET_DIR/strings/0x409/serialnumber"
echo "omnipha" > "$GADGET_DIR/strings/0x409/manufacturer"
echo "SM7635 USB debug" > "$GADGET_DIR/strings/0x409/product"

NET_DIR="$GADGET_DIR/functions/${NET_FUNC}.usb0"
mkdir -p "$NET_DIR"
if [ -w "$NET_DIR/dev_addr" ]; then
	echo "$DEV_MAC" > "$NET_DIR/dev_addr"
fi
if [ -w "$NET_DIR/host_addr" ]; then
	echo "$HOST_MAC" > "$NET_DIR/host_addr"
fi

ACM_DIR="$GADGET_DIR/functions/acm.usb0"
mkdir -p "$ACM_DIR"
if [ -w "$ACM_DIR/console" ]; then
	echo 1 > "$ACM_DIR/console"
fi

CFG_DIR="$GADGET_DIR/configs/c.1"
mkdir -p "$CFG_DIR/strings/0x409"
echo "$NET_FUNC + ACM" > "$CFG_DIR/strings/0x409/configuration"
echo 500 > "$CFG_DIR/MaxPower"

[ -L "$CFG_DIR/${NET_FUNC}.usb0" ] || ln -s "$NET_DIR" "$CFG_DIR/${NET_FUNC}.usb0"
[ -L "$CFG_DIR/acm.usb0" ] || ln -s "$ACM_DIR" "$CFG_DIR/acm.usb0"

if [ "$NET_FUNC" = "rndis" ]; then
	echo 1 > "$GADGET_DIR/os_desc/use"
	echo 0xcd > "$GADGET_DIR/os_desc/b_vendor_code"
	echo "MSFT100" > "$GADGET_DIR/os_desc/qw_sign"
	echo "RNDIS" > "$NET_DIR/os_desc/interface.rndis/compatible_id"
	echo "5162001" > "$NET_DIR/os_desc/interface.rndis/sub_compatible_id"
	[ -L "$GADGET_DIR/os_desc/c.1" ] || ln -s "$CFG_DIR" "$GADGET_DIR/os_desc/c.1"
fi

echo "$UDC" > "$GADGET_DIR/UDC"

IFACE="usb0"
if [ -r "$NET_DIR/ifname" ]; then
	READ_IFACE="$(cat "$NET_DIR/ifname" 2>/dev/null || true)"
	if [ -n "$READ_IFACE" ]; then
		IFACE="$READ_IFACE"
	fi
fi

if [ "$GADGET_IP" != "none" ]; then
	if command -v ip >/dev/null 2>&1; then
		ip link set "$IFACE" up || true
		ip addr replace "$GADGET_IP" dev "$IFACE" || true
	elif command -v ifconfig >/dev/null 2>&1; then
		IP_ONLY="${GADGET_IP%/*}"
		ifconfig "$IFACE" "$IP_ONLY" netmask 255.255.255.0 up || true
	fi
fi

echo "gadget-setup: bound $GADGET_NAME ($NET_FUNC + acm) to $UDC ($IFACE=$GADGET_IP)"
