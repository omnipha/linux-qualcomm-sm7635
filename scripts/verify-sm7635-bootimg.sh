#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Unpack and verify SM7635 boot images produced by scripts/build-sm7635-bootimg.sh.
set -euo pipefail

ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
DIST_DIR=${1:-${DIST_DIR:-$ROOT/out/dist}}

die() { printf 'error: %s\n' "$*" >&2; exit 1; }
for tool in unpack_bootimg python3 lz4 dtc sha256sum; do
	command -v "$tool" >/dev/null 2>&1 || die "missing required tool: $tool"
done

for f in boot.img init_boot.img vendor_boot.img boot-standalone.img \
	dtbo-empty.img dtbo-noop.img Image.gz milos-nothing-asteroids-pro.dtb \
	initramfs.cpio.lz4 vendor_ramdisk.cpio.lz4 SHA256SUMS; do
	[ -s "$DIST_DIR/$f" ] || die "missing artifact: $DIST_DIR/$f"
done

(
	cd "$DIST_DIR"
	sha256sum -c SHA256SUMS >/dev/null
)

TMP=$(mktemp -d "${TMPDIR:-/tmp}/sm7635-verify.XXXXXXXX")
trap 'rm -rf "$TMP"' EXIT

echo "=== Verifying unpacked boot images in $DIST_DIR ==="
unpack_bootimg --boot_img "$DIST_DIR/boot.img" --out "$TMP/boot" > "$TMP/boot.info"
unpack_bootimg --boot_img "$DIST_DIR/init_boot.img" --out "$TMP/init_boot" > "$TMP/init_boot.info"
unpack_bootimg --boot_img "$DIST_DIR/vendor_boot.img" --out "$TMP/vendor_boot" > "$TMP/vendor_boot.info"
unpack_bootimg --boot_img "$DIST_DIR/boot-standalone.img" --out "$TMP/standalone" > "$TMP/standalone.info"

python3 - "$ROOT" "$DIST_DIR" "$TMP" <<'PY'
import base64
import pathlib
import stat
import struct
import subprocess
import sys

root = pathlib.Path(sys.argv[1])
dist = pathlib.Path(sys.argv[2])
tmp = pathlib.Path(sys.argv[3])

failures = []

def check(desc, cond):
    status = "PASS" if cond else "FAIL"
    print(f"[{status}] {desc}")
    if not cond:
        failures.append(desc)

boot_info = (tmp / "boot.info").read_text()
init_info = (tmp / "init_boot.info").read_text()
vendor_info = (tmp / "vendor_boot.info").read_text()
standalone_info = (tmp / "standalone.info").read_text()

# Header versions and offsets
check("boot.img header version == 4", "boot image header version: 4" in boot_info)
check("init_boot.img header version == 4", "boot image header version: 4" in init_info)
check("vendor_boot.img header version == 4", "vendor boot image header version: 4" in vendor_info)
check("boot-standalone.img header version == 2", "boot image header version: 2" in standalone_info)

for label, info in [("vendor_boot.img", vendor_info), ("boot-standalone.img", standalone_info)]:
    check(f"{label} page size 4096", "page size: 0x00001000" in info or "page size: 4096" in info)
    check(f"{label} kernel_offset 0x8000", "kernel load address: 0x00008000" in info)
    check(f"{label} ramdisk_offset 0x01000000", "ramdisk load address: 0x01000000" in info)
    check(f"{label} tags_offset 0x0100", "kernel tags load address: 0x00000100" in info)
    check(f"{label} dtb_offset 0x01f00000", "dtb address: 0x0000000001f00000" in info)

# Exact payload matches
img_gz = (dist / "Image.gz").read_bytes()
init_lz4 = (dist / "initramfs.cpio.lz4").read_bytes()
dtb_pro = (dist / "milos-nothing-asteroids-pro.dtb").read_bytes()

check("boot.img kernel matches Image.gz", (tmp / "boot" / "kernel").read_bytes() == img_gz)
check("boot.img ramdisk is empty", (tmp / "boot" / "ramdisk").stat().st_size == 0)
check("init_boot.img kernel is empty", (tmp / "init_boot" / "kernel").stat().st_size == 0)
check("init_boot.img ramdisk matches initramfs.cpio.lz4", (tmp / "init_boot" / "ramdisk").read_bytes() == init_lz4)
check("vendor_boot.img dtb matches Pro DTB", (tmp / "vendor_boot" / "dtb").read_bytes() == dtb_pro)
check("boot-standalone.img kernel matches Image.gz", (tmp / "standalone" / "kernel").read_bytes() == img_gz)
check("boot-standalone.img ramdisk matches initramfs.cpio.lz4", (tmp / "standalone" / "ramdisk").read_bytes() == init_lz4)
check("boot-standalone.img dtb matches Pro DTB", (tmp / "standalone" / "dtb").read_bytes() == dtb_pro)

# Verify DTB content via dtc
dts_text = subprocess.check_output(
    ["dtc", "-q", "-I", "dtb", "-O", "dts", str(tmp / "vendor_boot" / "dtb")],
    text=True,
)
check("vendor_boot DTB contains nothing,asteroids-pro compatible", '"nothing,asteroids-pro"' in dts_text)
check("vendor_boot DTB contains qcom,msm-id", "qcom,msm-id =" in dts_text)
check("vendor_boot DTB contains qcom,board-id", "qcom,board-id =" in dts_text)
check("vendor_boot DTB contains simple-framebuffer", '"simple-framebuffer"' in dts_text)

signed_tail = dist / "boot-signed-tail.img"
if signed_tail.exists():
    st_out = tmp / "signed_tail"
    st_info = subprocess.check_output(
        ["unpack_bootimg", "--boot_img", str(signed_tail), "--out", str(st_out)],
        text=True,
    )
    st_bytes = signed_tail.read_bytes()
    boot_bytes = (dist / "boot.img").read_bytes()
    check("boot-signed-tail.img size == 100663296", len(st_bytes) == 100663296)
    check("boot-signed-tail.img header version == 4", "boot image header version: 4" in st_info)
    check("boot-signed-tail.img kernel matches Image.gz", (st_out / "kernel").read_bytes() == img_gz)
    check("boot-signed-tail.img zero-padded before offset 13955072",
          len(boot_bytes) <= 13955072 and st_bytes[len(boot_bytes):13955072] == bytes(13955072 - len(boot_bytes)))
    check("boot-signed-tail.img preserves AVB0 records and AVBf footer",
          st_bytes[13955072:13955076] == b"AVB0" and st_bytes[13971456:13971460] == b"AVB0" and st_bytes[-64:-60] == b"AVBf")

vboot_swap = dist / "vendor_boot-dtb-swap.img"
if vboot_swap.exists():
    vs_out = tmp / "vboot_swap"
    vs_info = subprocess.check_output(
        ["unpack_bootimg", "--boot_img", str(vboot_swap), "--out", str(vs_out)],
        text=True,
    )
    vs_bytes = vboot_swap.read_bytes()
    check("vendor_boot-dtb-swap.img size == 100663296", len(vs_bytes) == 100663296)
    check("vendor_boot-dtb-swap.img header version == 4", "vendor boot image header version: 4" in vs_info)
    check("vendor_boot-dtb-swap.img dtb matches Pro DTB", (vs_out / "dtb").read_bytes() == dtb_pro)
    check("vendor_boot-dtb-swap.img strips nosoftlockup from vendor cmdline", "nosoftlockup" not in vs_info)
    check("vendor_boot-dtb-swap.img preserves AVB0 and AVBf tail",
          vs_bytes[18255872:18255876] == b"AVB0" and vs_bytes[-64:-60] == b"AVBf")

vboot_hybrid = dist / "vendor_boot-hybrid.img"
if vboot_hybrid.exists():
    vh_out = tmp / "vboot_hybrid"
    vh_info = subprocess.check_output(
        ["unpack_bootimg", "--boot_img", str(vboot_hybrid), "--out", str(vh_out)],
        text=True,
    )
    vh_bytes = vboot_hybrid.read_bytes()
    check("vendor_boot-hybrid.img size == 100663296", len(vh_bytes) == 100663296)
    check("vendor_boot-hybrid.img header version == 4", "vendor boot image header version: 4" in vh_info)
    check("vendor_boot-hybrid.img strips nosoftlockup from vendor cmdline", "nosoftlockup" not in vh_info)
    check("vendor_boot-hybrid.img preserves AVB0 and AVBf tail",
          vh_bytes[18255872:18255876] == b"AVB0" and vh_bytes[-64:-60] == b"AVBf")
    dtb_bundle = (vh_out / "dtb").read_bytes()
    pos, fdt_parts = 0, []
    while pos < len(dtb_bundle):
        mgc, tsz = struct.unpack_from(">II", dtb_bundle, pos)
        if mgc != 0xd00dfeed or tsz < 40 or pos + tsz > len(dtb_bundle):
            break
        fdt_parts.append(dtb_bundle[pos:pos + tsz])
        pos += tsz
    check("vendor_boot-hybrid.img contains 20 valid DTBs", len(fdt_parts) == 20 and pos == len(dtb_bundle))
    if len(fdt_parts) > 9:
        (tmp / "hybrid9.dtb").write_bytes(fdt_parts[9])
        hy_dts = subprocess.check_output(
            ["dtc", "-q", "-I", "dtb", "-O", "dts", str(tmp / "hybrid9.dtb")],
            text=True,
        )
        for marker in [
            '"simple-framebuffer"',
            "cont-splash@e3940000",
            "mem-type = <0x01>;",
            '"qcom,milos-rpmh-clk"',
            '"qcom,milos-gcc"',
            '"qcom,milos-smmu-500"',
            '"qcom,pmiv0104-eusb2-repeater"',
            "reg = <0x07 0x00>;",
            '"qcom,milos-dwc3"',
            '"qcom,milos-tlmm"',
            '"qcom,milos-dispcc"',
            '"qcom,milos-mdss"',
            '"qcom,milos-dpu"',
            '"qcom,milos-dsi-ctrl"',
            '"qcom,milos-dsi-phy-4nm"',
            '"nothing,asteroids-pro-rm69220"',
            '"vddic_1v8_t0"',
            '"vreg_l9b"',
            '"vreg_l19b"',
            '"qcom,milos-mmss-noc"',
            '"mdp0-mem"',
            "mode-bootloader = <0x02>;",
        ]:
            check(f"vendor_boot-hybrid.img DTB #9 contains {marker}", marker in hy_dts)

# Verify dtbo-empty.img header
dtbo_bytes = (dist / "dtbo-empty.img").read_bytes()
magic, total_sz, hdr_sz, entry_sz, entry_cnt, entries_off, page_sz, ver = struct.unpack(">8I", dtbo_bytes[:32])
check("dtbo-empty.img valid DTBO v0 with 0 entries (4096 B)",
      len(dtbo_bytes) == 4096 and magic == 0xd7b7ab1e and entry_cnt == 0 and total_sz == 32)

noop_bytes = (dist / "dtbo-noop.img").read_bytes()
n_magic, n_total, n_hdr, n_esz, n_cnt, n_eoff, n_psz, n_ver = struct.unpack(">8I", noop_bytes[:32])
e_sz, e_off, e_id, e_rev, c0, c1, c2, c3 = struct.unpack(">8I", noop_bytes[32:64])
noop_ok = (len(noop_bytes) == 4096 and n_magic == 0xd7b7ab1e and n_cnt == 1 and n_total == 64 + e_sz and e_off == 64)
if noop_ok:
    (tmp / "noop.dtbo").write_bytes(noop_bytes[e_off:e_off+e_sz])
    rc = subprocess.call(["fdtoverlay", "-i", str(dist / "milos-nothing-asteroids-pro.dtb"),
                          "-o", str(tmp / "noop-merged.dtb"), str(tmp / "noop.dtbo")],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    noop_ok = (rc == 0)
check("dtbo-noop.img valid 1-entry DTBO applying cleanly via fdtoverlay", noop_ok)

dtbo_swap = dist / "dtbo-swap-65.img"
if dtbo_swap.exists():
    ds_bytes = dtbo_swap.read_bytes()
    d_magic, d_total, d_hdr, d_esz, d_cnt, d_eoff, d_psz, d_ver = struct.unpack(">8I", ds_bytes[:32])
    s65_sz, s65_off = struct.unpack(">2I", ds_bytes[d_eoff + 65 * d_esz:d_eoff + 65 * d_esz + 8])
    cur_off = d_eoff + d_cnt * d_esz
    contig_ok = (d_total <= 20037632)
    for idx in range(d_cnt):
        esz_i, eoff_i = struct.unpack(">2I", ds_bytes[d_eoff + idx * d_esz:d_eoff + idx * d_esz + 8])
        if eoff_i != cur_off:
            contig_ok = False
            break
        cur_off += esz_i
    contig_ok = contig_ok and (cur_off == d_total)
    ds_ok = (len(ds_bytes) == 25165824 and d_magic == 0xd7b7ab1e and d_cnt == 76 and contig_ok
             and ds_bytes[20037632:20037636] == b"AVB0" and ds_bytes[-64:-60] == b"AVBf")
    if ds_ok:
        (tmp / "swap65.dtbo").write_bytes(ds_bytes[s65_off:s65_off + s65_sz])
        rc = subprocess.call(["fdtoverlay", "-i", str(dist / "milos-nothing-asteroids-pro.dtb"),
                              "-o", str(tmp / "swap65-merged.dtb"), str(tmp / "swap65.dtbo")],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        ds_ok = (rc == 0)
    check("dtbo-swap-65.img valid 24 MiB stock DTBO with entry 65 swapped + AVB tail", ds_ok)

# Decompress and inspect initramfs cpio
cpio_bytes = subprocess.check_output(["lz4", "-d", "-c", str(dist / "initramfs.cpio.lz4")])
pos = 0
entries = {}
while pos < len(cpio_bytes):
    if cpio_bytes[pos:pos+6] not in (b"070701", b"070702"):
        break
    mode = int(cpio_bytes[pos+14:pos+22], 16)
    uid = int(cpio_bytes[pos+22:pos+30], 16)
    gid = int(cpio_bytes[pos+30:pos+38], 16)
    mtime = int(cpio_bytes[pos+46:pos+54], 16)
    filesize = int(cpio_bytes[pos+54:pos+62], 16)
    rmaj = int(cpio_bytes[pos+78:pos+86], 16)
    rmin = int(cpio_bytes[pos+86:pos+94], 16)
    namesize = int(cpio_bytes[pos+94:pos+102], 16)
    name = cpio_bytes[pos+110:pos+110+namesize-1].decode("utf-8", "replace")
    if name == "TRAILER!!!":
        break
    pos += 110 + namesize
    if pos % 4:
        pos += 4 - (pos % 4)
    data = cpio_bytes[pos:pos+filesize]
    pos += filesize
    if pos % 4:
        pos += 4 - (pos % 4)
    entries[name] = {
        "mode": mode, "uid": uid, "gid": gid, "mtime": mtime,
        "rmaj": rmaj, "rmin": rmin, "data": data,
    }

check("all initramfs entries owned by uid=0 gid=0", all(e["uid"] == 0 and e["gid"] == 0 for e in entries.values()))
mtimes = {e["mtime"] for e in entries.values()}
check("all initramfs entries share a single reproducible mtime", len(mtimes) == 1)

expected_devs = {
    "dev/console": (5, 1), "dev/kmsg": (1, 11), "dev/null": (1, 3),
    "dev/zero": (1, 5), "dev/ptmx": (5, 2), "dev/tty": (5, 0),
    "dev/tty0": (4, 0), "dev/tty1": (4, 1),
}
for dev, (maj, min_) in expected_devs.items():
    ok = dev in entries and stat.S_ISCHR(entries[dev]["mode"]) and entries[dev]["rmaj"] == maj and entries[dev]["rmin"] == min_
    check(f"initramfs char node {dev} ({maj}:{min_})", ok)

for cpio_path, src_rel in [
    ("init", "Documentation/nothing-asteroids-pro/initramfs-init"),
    ("sbin/gadget-setup.sh", "Documentation/nothing-asteroids-pro/gadget-setup.sh"),
    ("sbin/reboot-bootloader", "Documentation/nothing-asteroids-pro/reboot-fastboot"),
    ("sbin/omnipha-root-init", "Documentation/nothing-asteroids-pro/rootfs-init"),
]:
    ok = (cpio_path in entries and stat.S_IMODE(entries[cpio_path]["mode"]) == 0o755
          and entries[cpio_path]["data"] == (root / src_rel).read_bytes())
    check(f"initramfs {cpio_path} executable and matches {src_rel}", ok)

for bin_name in ["bin/busybox", "bin/dropbear", "bin/restart2"]:
    b = entries.get(bin_name, {}).get("data", b"")
    ok = len(b) > 0 and b[:4] == b"\x7fELF" and b[4] == 2 and struct.unpack_from("<H", b, 18)[0] == 183
    check(f"initramfs {bin_name} is aarch64 64-bit ELF", ok)

ak = entries.get("root/.ssh/authorized_keys")
ak_ok = False
if ak and stat.S_IMODE(ak["mode"]) == 0o600:
    lines = ak["data"].decode("utf-8", "replace").strip().splitlines()
    if len(lines) == 1 and lines[0].split()[0] in ("ssh-ed25519", "ssh-rsa"):
        try:
            base64.b64decode(lines[0].split()[1], validate=True)
            ak_ok = True
        except Exception:
            pass
check("initramfs root/.ssh/authorized_keys mode 0600 valid SSH pubkey", ak_ok)

forbidden_exts = {".key", ".pem", ".p12", ".pfx", ".mbn", ".bin", ".elf", ".fw"}
forbidden_names = {"id_rsa", "id_ed25519", "id_ecdsa", "id_dsa", "dropbear_ed25519_host_key"}
violations = [
    n for n in entries
    if pathlib.Path(n).name in forbidden_names or pathlib.Path(n).suffix.lower() in forbidden_exts
]
check("no private keys or firmware blobs in initramfs", len(violations) == 0)

if failures:
    sys.exit(1)
PY

echo ""
echo "=== Verified SHA-256 summary ==="
cat "$DIST_DIR/SHA256SUMS"
echo "ALL VERIFICATION CHECKS PASSED"
