#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Repack init_boot.img deterministically from an existing base init_boot.img.

Replaces /init (and optional extra files) inside the LZ4 cpio newc ramdisk
without requiring host clang or fakeroot, preserving device nodes, permissions,
and the 8 MiB Slot B partition envelope.
"""

import argparse
import os
import pathlib
import stat
import subprocess
import tempfile

PART_SIZE = 8 * 1024 * 1024
SOURCE_DATE_EPOCH = int(os.environ.get("SOURCE_DATE_EPOCH", "1797072000"))


def parse_cpio_newc(buf: bytes) -> list[dict]:
    entries = []
    pos = 0
    while pos < len(buf):
        magic = buf[pos : pos + 6]
        if magic not in (b"070701", b"070702"):
            raise ValueError(f"unexpected cpio magic {magic!r} at offset {pos}")
        hdr = buf[pos : pos + 110].decode("ascii")
        fields = [int(hdr[6 + i * 8 : 14 + i * 8], 16) for i in range(13)]
        (
            ino,
            mode,
            uid,
            gid,
            nlink,
            mtime,
            filesize,
            devmajor,
            devminor,
            rdevmajor,
            rdevminor,
            namesize,
            check,
        ) = fields
        name_start = pos + 110
        name = buf[name_start : name_start + namesize - 1].decode("utf-8")
        pos = (name_start + namesize + 3) & ~3
        data = buf[pos : pos + filesize]
        pos = (pos + filesize + 3) & ~3
        if name == "TRAILER!!!":
            break
        entries.append(
            {
                "name": name,
                "ino": ino,
                "mode": mode,
                "uid": uid,
                "gid": gid,
                "nlink": nlink,
                "mtime": mtime,
                "devmajor": devmajor,
                "devminor": devminor,
                "rdevmajor": rdevmajor,
                "rdevminor": rdevminor,
                "data": data,
            }
        )
    return entries


def build_cpio_newc(entries: list[dict]) -> bytes:
    out = bytearray()
    for idx, e in enumerate(entries, start=1):
        name_bytes = e["name"].encode("utf-8") + b"\x00"
        data = e["data"]
        hdr = (
            f"070701"
            f"{idx:08x}"
            f"{e['mode']:08x}"
            f"{e['uid']:08x}"
            f"{e['gid']:08x}"
            f"{e['nlink']:08x}"
            f"{e['mtime']:08x}"
            f"{len(data):08x}"
            f"{e['devmajor']:08x}"
            f"{e['devminor']:08x}"
            f"{e['rdevmajor']:08x}"
            f"{e['rdevminor']:08x}"
            f"{len(name_bytes):08x}"
            f"{0:08x}"
        ).encode("ascii")
        out.extend(hdr)
        out.extend(name_bytes)
        while len(out) % 4:
            out.append(0)
        out.extend(data)
        while len(out) % 4:
            out.append(0)

    trailer = b"TRAILER!!!\x00"
    hdr = (
        f"070701"
        f"{0:08x}{0:08x}{0:08x}{0:08x}"
        f"{1:08x}{0:08x}{0:08x}{0:08x}"
        f"{0:08x}{0:08x}{0:08x}{len(trailer):08x}{0:08x}"
    ).encode("ascii")
    out.extend(hdr)
    out.extend(trailer)
    while len(out) % 512:
        out.append(0)
    return bytes(out)


def upsert_file(entries: list[dict], dst: str, payload: bytes, mode_octal: int) -> None:
    dst = dst.lstrip("./")
    mode = stat.S_IFREG | mode_octal
    for e in entries:
        if e["name"] == dst:
            e["mode"] = mode
            e["uid"] = 0
            e["gid"] = 0
            e["mtime"] = SOURCE_DATE_EPOCH
            e["data"] = payload
            return
    entries.append(
        {
            "name": dst,
            "ino": 0,
            "mode": mode,
            "uid": 0,
            "gid": 0,
            "nlink": 1,
            "mtime": SOURCE_DATE_EPOCH,
            "devmajor": 0,
            "devminor": 0,
            "rdevmajor": 0,
            "rdevminor": 0,
            "data": payload,
        }
    )


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-init-boot", required=True)
    ap.add_argument("--init", required=True)
    ap.add_argument("--extra", action="append", default=[], help="SRC:DST[:OCTAL_MODE]")
    ap.add_argument("--output", required=True)
    ap.add_argument("--preserve-avb-footer", action="store_true")
    args = ap.parse_args()

    base_bytes = pathlib.Path(args.base_init_boot).read_bytes()
    with tempfile.TemporaryDirectory(prefix="sm7635-ib-") as tmpdir:
        tmp = pathlib.Path(tmpdir)
        subprocess.check_call(
            ["unpack_bootimg", "--boot_img", args.base_init_boot, "--out", str(tmp)],
            stdout=subprocess.DEVNULL,
        )
        cpio_raw = subprocess.check_output(["lz4", "-d", "-c", str(tmp / "ramdisk")])
        entries = parse_cpio_newc(cpio_raw)

        upsert_file(entries, "init", pathlib.Path(args.init).read_bytes(), 0o755)
        for spec in args.extra:
            parts = spec.split(":")
            if len(parts) not in (2, 3):
                raise SystemExit(f"invalid --extra spec: {spec}")
            src, dst = parts[0], parts[1]
            mode_oct = int(parts[2], 8) if len(parts) == 3 else 0o755
            upsert_file(entries, dst, pathlib.Path(src).read_bytes(), mode_oct)

        entries.sort(key=lambda e: e["name"])
        new_cpio = build_cpio_newc(entries)
        new_lz4 = subprocess.check_output(["lz4", "-l", "-9", "-c"], input=new_cpio)
        ramdisk_lz4 = tmp / "new-ramdisk.cpio.lz4"
        ramdisk_lz4.write_bytes(new_lz4)

        raw_boot = tmp / "init_boot_raw.img"
        subprocess.check_call(
            [
                "mkbootimg",
                "--header_version",
                "4",
                "--ramdisk",
                str(ramdisk_lz4),
                "--output",
                str(raw_boot),
            ]
        )
        img = raw_boot.read_bytes()
        if len(img) > PART_SIZE - 64:
            raise SystemExit(f"repacked init_boot ({len(img)} B) exceeds partition limit {PART_SIZE - 64}")

        if args.preserve_avb_footer and len(base_bytes) == PART_SIZE and base_bytes[-64:-60] == b"AVBf":
            padded = img + bytes(PART_SIZE - 64 - len(img)) + base_bytes[-64:]
        else:
            padded = img + bytes(PART_SIZE - len(img))

        out_path = pathlib.Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(padded)
        print(f"Wrote {out_path} ({len(padded)} B, ramdisk {len(new_lz4)} B, {len(entries)} cpio entries)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
