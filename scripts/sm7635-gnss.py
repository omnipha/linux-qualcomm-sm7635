#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""SM7635 MPSS QMI LOC GNSS daemon and NMEA 0183 bridge.

Connects to Qualcomm MPSS QMI Location service (service 16, version 2) directly
over AF_QIPCRTR, runs the vendor-required session startup sequence:
  0x00BA REGISTER_MASTER_CLIENT (key=0xbaabcdef)
  0x0020 INFORM_CLIENT_REVISION (rev=2)
  0x0021 REG_EVENTS (mask + vendor TLV 0x10="HAL", 0x11=1)
  0x0038 INJECT_UTC_TIME
  0x0022 START (1 Hz periodic with intermediate reports)
and translates 0x0024 (POSITION_REPORT) and 0x0025 (GNSS_SV_INFO) indications
into NMEA 0183 sentences (GNRMC, GNGGA, GNGSA, GSV) on stdout and/or a raw PTY
device consumed by gpsd.
"""

import argparse
import datetime
import errno
import fcntl
import logging
import os
import pty
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time
import tty

AF_QIPCRTR = 42
LOC_SERVICE_ID = 16
LOC_SERVICE_VERSION = 2

QMI_FLAG_REQUEST = 0x00
QMI_FLAG_RESPONSE = 0x02
QMI_FLAG_INDICATION = 0x04

MSG_INFORM_CLIENT_REVISION = 0x0020
MSG_REG_EVENTS = 0x0021
MSG_START = 0x0022
MSG_STOP = 0x0023
MSG_POSITION_REPORT = 0x0024
MSG_GNSS_SV_INFO = 0x0025
MSG_INJECT_UTC_TIME = 0x0038
MSG_REGISTER_MASTER_CLIENT = 0x00BA

EVT_POSITION_REPORT = 0x0001
EVT_GNSS_SV_INFO = 0x0002
EVT_ENGINE_STATE = 0x0080
EVT_FIX_SESSION_STATE = 0x0100

REG_EVENT_MASK = (
    EVT_POSITION_REPORT
    | EVT_GNSS_SV_INFO
    | EVT_ENGINE_STATE
    | EVT_FIX_SESSION_STATE
)

# QmiLocSystem -> NMEA talker prefix
SV_TALKERS = {
    1: "GP",  # GPS
    2: "GA",  # Galileo
    3: "GP",  # SBAS (NMEA uses GP/PRN)
    4: "GB",  # BeiDou / Compass
    5: "GL",  # GLONASS
}

SV_ENTRY_STRUCT = struct.Struct("<IIHBBIfff")
M_PER_SEC_TO_KNOTS = 1.9438444924406

LOG = logging.getLogger("sm7635-gnss")


def pack_tlvs(tlvs: list[tuple[int, bytes]]) -> bytes:
    """Encode a list of (type, value_bytes) pairs as QMI TLVs."""
    return b"".join(struct.pack("<BH", t, len(v)) + v for t, v in tlvs)


def parse_tlvs(payload: bytes) -> dict[int, bytes]:
    """Decode QMI TLV stream into a {type: value_bytes} mapping."""
    out: dict[int, bytes] = {}
    pos = 0
    while pos + 3 <= len(payload):
        t, ln = struct.unpack_from("<BH", payload, pos)
        pos += 3
        if pos + ln > len(payload):
            break
        out[t] = payload[pos : pos + ln]
        pos += ln
    return out


def encode_qmi(flags: int, tx_id: int, msg_id: int, tlvs: list[tuple[int, bytes]]) -> bytes:
    """Build a raw QMI message (no QMUX header, suitable for AF_QIPCRTR)."""
    body = pack_tlvs(tlvs)
    return struct.pack("<BHHH", flags, tx_id, msg_id, len(body)) + body


def decode_qmi(pkt: bytes) -> tuple[int, int, int, dict[int, bytes]]:
    """Parse a raw QMI packet into (flags, tx_id, msg_id, tlvs)."""
    if len(pkt) < 7:
        raise ValueError(f"short QMI packet ({len(pkt)} bytes)")
    flags, tx_id, msg_id, tlv_len = struct.unpack_from("<BHHH", pkt, 0)
    return flags, tx_id, msg_id, parse_tlvs(pkt[7 : 7 + tlv_len])


def lookup_loc_endpoint(wait_timeout: float) -> tuple[int, int]:
    """Resolve MPSS QMI LOC (service 16, version 2) QRTR (node, port)."""
    deadline = time.monotonic() + wait_timeout
    pattern = re.compile(
        rf"^\s*{LOC_SERVICE_ID}\s+{LOC_SERVICE_VERSION}\s+\d+\s+(\d+)\s+(\d+)\b"
    )
    last_err = ""
    while True:
        try:
            out = subprocess.check_output(
                ["qrtr-lookup"], text=True, stderr=subprocess.STDOUT, timeout=5
            )
            for line in out.splitlines():
                m = pattern.match(line)
                if m:
                    return int(m.group(1)), int(m.group(2))
            last_err = "service 16 v2 not yet registered in qrtr-lookup"
        except (subprocess.SubprocessError, OSError) as exc:
            last_err = str(exc)

        if time.monotonic() >= deadline:
            raise TimeoutError(
                f"timed out waiting for QMI LOC QRTR service ({last_err})"
            )
        time.sleep(1.0)


def nmea_sentence(body: str) -> str:
    """Wrap an NMEA body (without leading '$' or trailing '*') with checksum and CRLF."""
    csum = 0
    for ch in body.encode("ascii"):
        csum ^= ch
    return f"${body}*{csum:02X}\r\n"


def format_nmea_coord(deg: float, is_lon: bool) -> tuple[str, str]:
    """Format signed decimal degrees as (ddmm.mmmmmm or dddmm.mmmmmm, hemisphere)."""
    if is_lon:
        hemi = "E" if deg >= 0 else "W"
        deg_width = 3
    else:
        hemi = "N" if deg >= 0 else "S"
        deg_width = 2

    val = abs(deg)
    whole_deg = int(val)
    minutes = (val - whole_deg) * 60.0
    if round(minutes, 6) >= 60.0:
        whole_deg += 1
        minutes = 0.0
    return f"{whole_deg:0{deg_width}d}{minutes:09.6f}", hemi


def utc_fields(utc_ms: int | None) -> tuple[str, str]:
    """Return (hhmmss.ss, ddmmyy) in UTC."""
    ts = utc_ms / 1000.0 if utc_ms and utc_ms > 0 else time.time()
    dt = datetime.datetime.fromtimestamp(ts, tz=datetime.timezone.utc)
    cs = dt.microsecond // 10000
    return f"{dt:%H%M%S}.{cs:02d}", f"{dt:%d%m%y}"


def parse_position_report(tlvs: dict[int, bytes]) -> dict:
    """Decode QMI_LOC_EVENT_POSITION_REPORT_IND (0x0024) TLVs."""
    rep: dict = {}
    if 0x01 in tlvs and len(tlvs[0x01]) >= 4:
        rep["status"] = struct.unpack_from("<I", tlvs[0x01])[0]
    else:
        rep["status"] = -1
    if 0x10 in tlvs and len(tlvs[0x10]) >= 8:
        rep["lat"] = struct.unpack_from("<d", tlvs[0x10])[0]
    if 0x11 in tlvs and len(tlvs[0x11]) >= 8:
        rep["lon"] = struct.unpack_from("<d", tlvs[0x11])[0]
    if 0x12 in tlvs and len(tlvs[0x12]) >= 4:
        rep["hor_unc"] = struct.unpack_from("<f", tlvs[0x12])[0]
    if 0x18 in tlvs and len(tlvs[0x18]) >= 4:
        rep["speed_mps"] = struct.unpack_from("<f", tlvs[0x18])[0]
    if 0x1A in tlvs and len(tlvs[0x1A]) >= 4:
        rep["alt_ellipsoid"] = struct.unpack_from("<f", tlvs[0x1A])[0]
    if 0x1B in tlvs and len(tlvs[0x1B]) >= 4:
        rep["alt_msl"] = struct.unpack_from("<f", tlvs[0x1B])[0]
    if 0x20 in tlvs and len(tlvs[0x20]) >= 4:
        rep["heading"] = struct.unpack_from("<f", tlvs[0x20])[0]
    if 0x24 in tlvs and len(tlvs[0x24]) >= 12:
        rep["dop"] = struct.unpack_from("<fff", tlvs[0x24])
    if 0x25 in tlvs and len(tlvs[0x25]) >= 8:
        rep["utc_ms"] = struct.unpack_from("<Q", tlvs[0x25])[0]
    if 0x2C in tlvs and len(tlvs[0x2C]) >= 1:
        cnt = tlvs[0x2C][0]
        avail = (len(tlvs[0x2C]) - 1) // 2
        n = min(cnt, avail)
        if n > 0:
            rep["sats_used"] = list(struct.unpack_from(f"<{n}H", tlvs[0x2C], 1))
    return rep


def parse_sv_info(tlvs: dict[int, bytes]) -> list[dict]:
    """Decode QMI_LOC_EVENT_GNSS_SV_INFO_IND (0x0025) satellite list."""
    raw = tlvs.get(0x10)
    if not raw or len(raw) < 1:
        return []
    count = raw[0]
    svs: list[dict] = []
    pos = 1
    for _ in range(count):
        if pos + SV_ENTRY_STRUCT.size > len(raw):
            break
        valid, system, sv_id, _health, _status, _nav, elev, azim, snr = (
            SV_ENTRY_STRUCT.unpack_from(raw, pos)
        )
        pos += SV_ENTRY_STRUCT.size
        svs.append(
            {
                "valid": valid,
                "system": system,
                "sv_id": sv_id,
                "elev": elev,
                "azim": azim,
                "snr": snr,
            }
        )
    return svs


def format_gsv_sentences(svs: list[dict]) -> list[str]:
    """Build NMEA GSV sentences grouped by constellation."""
    if not svs:
        return [nmea_sentence("GPGSV,1,1,00")]

    grouped: dict[str, list[dict]] = {}
    for sv in svs:
        talker = SV_TALKERS.get(sv["system"], "GN")
        grouped.setdefault(talker, []).append(sv)

    out: list[str] = []
    for talker, entries in grouped.items():
        total = len(entries)
        num_msgs = (total + 3) // 4
        for msg_idx in range(num_msgs):
            chunk = entries[msg_idx * 4 : (msg_idx + 1) * 4]
            parts = [f"{talker}GSV,{num_msgs},{msg_idx + 1},{total:02d}"]
            for sv in chunk:
                valid = sv["valid"]
                prn = f"{sv['sv_id']:02d}" if (valid & 0x02) else ""
                elev = f"{int(round(sv['elev'])):02d}" if (valid & 0x40) else ""
                azim = f"{int(round(sv['azim'])):03d}" if (valid & 0x80) else ""
                snr = f"{int(round(sv['snr'])):02d}" if (valid & 0x100) and sv["snr"] > 0 else ""
                parts.extend([prn, elev, azim, snr])
            out.append(nmea_sentence(",".join(parts)))
    return out


def build_nmea_burst(rep: dict, svs: list[dict]) -> list[str]:
    """Generate GNRMC, GNGGA, GNGSA, and GSV NMEA sentences for one report."""
    hhmmss, ddmmyy = utc_fields(rep.get("utc_ms"))
    has_fix = rep.get("status") == 0 and "lat" in rep and "lon" in rep

    if has_fix:
        lat_s, ns = format_nmea_coord(rep["lat"], is_lon=False)
        lon_s, ew = format_nmea_coord(rep["lon"], is_lon=True)
        rmc_stat = "A"
        rmc_mode = "A"
        gga_qual = "1"
        spd_kn = f"{rep['speed_mps'] * M_PER_SEC_TO_KNOTS:.2f}" if "speed_mps" in rep else "0.00"
        cog = f"{rep['heading']:.1f}" if "heading" in rep else "0.0"
        alt_msl = f"{rep['alt_msl']:.1f}" if "alt_msl" in rep else ""
        if "alt_ellipsoid" in rep and "alt_msl" in rep:
            geoid = f"{rep['alt_ellipsoid'] - rep['alt_msl']:.1f}"
        else:
            geoid = ""
        gsa_mode = "3" if alt_msl else "2"
    else:
        lat_s = ns = lon_s = ew = ""
        rmc_stat = "V"
        rmc_mode = "N"
        gga_qual = "0"
        spd_kn = cog = alt_msl = geoid = ""
        gsa_mode = "1"

    sats_used = rep.get("sats_used", [])
    n_used = len(sats_used) if has_fix else 0
    pdop, hdop, vdop = rep.get("dop", (None, None, None))
    pdop_s = f"{pdop:.2f}" if pdop is not None and 0.0 < pdop < 99.0 else ""
    hdop_s = f"{hdop:.2f}" if hdop is not None and 0.0 < hdop < 99.0 else ""
    vdop_s = f"{vdop:.2f}" if vdop is not None and 0.0 < vdop < 99.0 else ""

    prn_slots = [f"{sats_used[i]:02d}" if i < len(sats_used) else "" for i in range(12)]
    alt_unit = "M" if alt_msl else ""
    geo_unit = "M" if geoid else ""

    burst = [
        nmea_sentence(
            f"GNRMC,{hhmmss},{rmc_stat},{lat_s},{ns},{lon_s},{ew},{spd_kn},{cog},{ddmmyy},,,{rmc_mode}"
        ),
        nmea_sentence(
            f"GNGGA,{hhmmss},{lat_s},{ns},{lon_s},{ew},{gga_qual},{n_used:02d},{hdop_s},{alt_msl},{alt_unit},{geoid},{geo_unit},,"
        ),
        nmea_sentence(
            f"GNGSA,A,{gsa_mode},{','.join(prn_slots)},{pdop_s},{hdop_s},{vdop_s}"
        ),
    ]
    burst.extend(format_gsv_sentences(svs))
    return burst


class PtySink:
    """Raw PTY endpoint exposed via a fixed symlink path for gpsd."""

    def __init__(self, link_path: str) -> None:
        self.link_path = link_path
        self.master_fd, self.slave_fd = pty.openpty()
        tty.setraw(self.slave_fd)
        attrs = termios.tcgetattr(self.slave_fd)
        attrs[2] |= termios.CLOCAL | termios.CREAD
        termios.tcsetattr(self.slave_fd, termios.TCSANOW, attrs)
        fcntl.fcntl(
            self.master_fd,
            fcntl.F_SETFL,
            fcntl.fcntl(self.master_fd, fcntl.F_GETFL) | os.O_NONBLOCK,
        )

        self.slave_path = os.ttyname(self.slave_fd)
        os.chmod(self.slave_path, 0o666)

        link_dir = os.path.dirname(os.path.abspath(link_path))
        os.makedirs(link_dir, exist_ok=True)
        fd, tmp_link = tempfile.mkstemp(prefix=".sm7635-gnss-", dir=link_dir)
        os.close(fd)
        os.unlink(tmp_link)
        os.symlink(self.slave_path, tmp_link)
        os.replace(tmp_link, link_path)
        LOG.info("PTY ready: %s -> %s", link_path, self.slave_path)

    def write(self, data: bytes) -> None:
        try:
            os.write(self.master_fd, data)
        except OSError as exc:
            if exc.errno not in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EIO):
                raise

    def close(self) -> None:
        for fd in (self.master_fd, self.slave_fd):
            if fd >= 0:
                try:
                    os.close(fd)
                except OSError:
                    pass
        self.master_fd = -1
        self.slave_fd = -1
        try:
            if os.path.islink(self.link_path) and os.readlink(self.link_path) == self.slave_path:
                os.unlink(self.link_path)
        except OSError:
            pass


class LocClient:
    """Minimal raw AF_QIPCRTR QMI LOC v2 session handler."""

    def __init__(self, endpoint: tuple[int, int]) -> None:
        self.endpoint = endpoint
        self.sock = socket.socket(AF_QIPCRTR, socket.SOCK_DGRAM)
        self.tx_id = 0

    def close(self) -> None:
        self.sock.close()

    def request(self, msg_id: int, tlvs: list[tuple[int, bytes]], timeout: float = 5.0) -> None:
        self.tx_id = (self.tx_id % 0xFFFE) + 1
        pkt = encode_qmi(QMI_FLAG_REQUEST, self.tx_id, msg_id, tlvs)
        self.sock.sendto(pkt, self.endpoint)

        deadline = time.monotonic() + timeout
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError(f"QMI LOC 0x{msg_id:04x} response timed out")
            self.sock.settimeout(rem)
            raw, _src = self.sock.recvfrom(4096)
            flags, rx_tx, rx_msg, rx_tlvs = decode_qmi(raw)
            if flags == QMI_FLAG_RESPONSE and rx_tx == self.tx_id and rx_msg == msg_id:
                res_tlv = rx_tlvs.get(0x02)
                if not res_tlv or len(res_tlv) < 4:
                    raise RuntimeError(f"QMI LOC 0x{msg_id:04x} missing result TLV")
                result, error = struct.unpack_from("<HH", res_tlv)
                if result != 0:
                    raise RuntimeError(
                        f"QMI LOC 0x{msg_id:04x} failed (result={result}, error=0x{error:04x})"
                    )
                return

    def start_session(self, session_id: int, interval_ms: int) -> None:
        self.request(MSG_REGISTER_MASTER_CLIENT, [(0x01, struct.pack("<I", 0xBAABCDEF))])
        self.request(MSG_INFORM_CLIENT_REVISION, [(0x01, struct.pack("<I", 2))])
        self.request(
            MSG_REG_EVENTS,
            [
                (0x01, struct.pack("<Q", REG_EVENT_MASK)),
                (0x10, b"HAL"),
                (0x11, struct.pack("<I", 1)),
            ],
        )
        utc_ms = int(time.time() * 1000)
        self.request(
            MSG_INJECT_UTC_TIME,
            [(0x01, struct.pack("<Q", utc_ms)), (0x02, struct.pack("<I", 5000))],
        )
        self.request(
            MSG_START,
            [
                (0x01, struct.pack("<B", session_id)),
                (0x10, struct.pack("<I", 1)),
                (0x12, struct.pack("<I", 1)),
                (0x13, struct.pack("<I", interval_ms)),
            ],
        )
        LOG.info(
            "QMI LOC session started on QRTR %s (1 Hz, interval=%d ms)",
            self.endpoint,
            interval_ms,
        )

    def stop_session(self, session_id: int) -> None:
        try:
            self.request(MSG_STOP, [(0x01, struct.pack("<B", session_id))], timeout=2.0)
        except Exception as exc:
            LOG.debug("QMI LOC stop failed during shutdown: %s", exc)

    def recv_indication(self, timeout: float = 2.0) -> tuple[int, dict[int, bytes]] | None:
        self.sock.settimeout(timeout)
        try:
            raw, _src = self.sock.recvfrom(4096)
        except socket.timeout:
            return None
        flags, _tx, msg_id, tlvs = decode_qmi(raw)
        if flags != QMI_FLAG_INDICATION:
            return None
        return msg_id, tlvs


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="SM7635 MPSS QMI LOC to NMEA 0183 bridge"
    )
    parser.add_argument(
        "--pty",
        metavar="PATH",
        help="Create a raw PTY slave symlinked at PATH (e.g. /run/sm7635-gnss.pty)",
    )
    parser.add_argument(
        "--stdout",
        action="store_true",
        help="Write generated NMEA 0183 sentences to stdout",
    )
    parser.add_argument(
        "--interval-ms",
        type=int,
        default=1000,
        help="Position fix report interval in ms (default: 1000)",
    )
    parser.add_argument(
        "--wait-timeout",
        type=float,
        default=30.0,
        help="Seconds to wait for QMI LOC QRTR registration (default: 30)",
    )
    parser.add_argument(
        "--max-reports",
        type=int,
        default=0,
        help="Stop cleanly after N POSITION_REPORT indications (0 = run forever)",
    )
    parser.add_argument(
        "-v",
        "--verbose",
        action="store_true",
        help="Enable debug logging to stderr",
    )
    return parser.parse_args()


def sd_notify_ready() -> None:
    """Notify systemd that the service and PTY endpoint are ready."""
    addr = os.environ.get("NOTIFY_SOCKET")
    if not addr:
        return
    if addr.startswith("@"):
        addr = "\0" + addr[1:]
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
        sock.sendto(b"READY=1", addr)


def main() -> int:
    args = parse_args()
    if not args.pty and not args.stdout:
        args.stdout = True

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(name)s %(levelname)s: %(message)s",
        stream=sys.stderr,
    )

    stop_requested = False

    def on_signal(signum: int, _frame: object) -> None:
        nonlocal stop_requested
        LOG.info("Received signal %d, stopping", signum)
        stop_requested = True

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)

    endpoint = lookup_loc_endpoint(args.wait_timeout)
    pty_sink = PtySink(args.pty) if args.pty else None
    client = LocClient(endpoint)
    session_id = 1
    latest_svs: list[dict] = []
    reports = 0
    silent_polls = 0

    try:
        client.start_session(session_id, args.interval_ms)
        sd_notify_ready()
        while not stop_requested:
            ind = client.recv_indication(timeout=2.0)
            if ind is None:
                silent_polls += 1
                if silent_polls >= 15:
                    LOG.error("No QMI LOC indications for 30 s, exiting")
                    return 1
                continue

            silent_polls = 0
            msg_id, tlvs = ind
            if msg_id == MSG_GNSS_SV_INFO:
                latest_svs = parse_sv_info(tlvs)
                LOG.debug("GNSS_SV_INFO: %d SVs", len(latest_svs))
            elif msg_id == MSG_POSITION_REPORT:
                rep = parse_position_report(tlvs)
                reports += 1
                LOG.debug(
                    "POSITION_REPORT #%d: status=%d hor_unc=%.1f svs=%d",
                    reports,
                    rep.get("status", -1),
                    rep.get("hor_unc", -1.0),
                    len(latest_svs),
                )
                burst = build_nmea_burst(rep, latest_svs)
                payload = "".join(burst).encode("ascii")
                if pty_sink is not None:
                    pty_sink.write(payload)
                if args.stdout:
                    sys.stdout.write("".join(burst))
                    sys.stdout.flush()
                if args.max_reports > 0 and reports >= args.max_reports:
                    break
    finally:
        client.stop_session(session_id)
        client.close()
        if pty_sink is not None:
            pty_sink.close()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
