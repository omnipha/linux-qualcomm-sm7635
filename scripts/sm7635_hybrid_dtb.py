#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Patch stock SM7635/Volcano vendor_boot DTB #9 ("Qualcomm Technologies, Inc.
Volcano SoC") in-place into a hybrid Linux 7.3 DTB for Nothing Phone (3a) Pro
(A059P / mb003) and repack stock vendor_boot preserving its ramdisk, vendor
bootconfig, and AVB tail.

Adapted from the in-place hybrid DTB workflow in linux-qualcomm-sm8450
(tools/gt2pro_hybrid_dtb.py) so ABL's DTB loader accepts the 20-DTB bundle
without triggering the standalone-DTB +14-15 s reset.
"""

from __future__ import annotations

import argparse
import lzma
import pathlib
import re
import struct
import subprocess
import tempfile

STOCK_PART_SIZE = 100663296
STOCK_VBMETA_OFF = 18255872
VNDRBOOT_HDR_FMT = "<8s5I2048sI16sIIQ4I"
VOLCANO_DTB_IDX = 9
EXPECTED_MODEL = 'model = "Qualcomm Technologies, Inc. Volcano SoC";'


def align_up(value: int, align: int) -> int:
    return ((value + align - 1) // align) * align


def pad_page(blob: bytes, page_size: int) -> bytes:
    rem = len(blob) % page_size
    return blob if rem == 0 else blob + b"\x00" * (page_size - rem)


def split_dtb_bundle(dtb_bin: bytes) -> list[bytes]:
    parts: list[bytes] = []
    pos = 0
    while pos < len(dtb_bin):
        if pos + 8 > len(dtb_bin):
            raise SystemExit(f"truncated FDT header at offset {pos}")
        magic, totalsize = struct.unpack_from(">II", dtb_bin, pos)
        if magic != 0xd00dfeed or totalsize < 40 or pos + totalsize > len(dtb_bin):
            raise SystemExit(f"invalid FDT entry at offset {pos}: magic={magic:#x} size={totalsize}")
        parts.append(dtb_bin[pos:pos + totalsize])
        pos += totalsize
    return parts


def find_node_block(dts: str, node_header_re: str) -> tuple[int, int]:
    """Return (start, end_exclusive) character span of a top-level or nested node block."""
    match = re.search(node_header_re, dts, flags=re.M)
    if not match:
        raise SystemExit(f"node not found matching {node_header_re!r}")
    start = match.start()
    brace_open = dts.find("{", match.start())
    depth = 0
    i = brace_open
    in_str = False
    while i < len(dts):
        ch = dts[i]
        if ch == '"' and (i == 0 or dts[i - 1] != "\\"):
            in_str = not in_str
        elif not in_str:
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    semi = dts.find(";", i)
                    if semi == -1:
                        raise SystemExit(f"missing ';' after node closing brace near offset {i}")
                    return start, semi + 1
        i += 1
    raise SystemExit(f"unterminated node matching {node_header_re!r}")


def replace_node_block(dts: str, node_header_re: str, new_block: str) -> str:
    start, end = find_node_block(dts, node_header_re)
    return dts[:start] + new_block + dts[end:]


def get_phandle(dts: str, node_header_re: str) -> str:
    start, end = find_node_block(dts, node_header_re)
    block = dts[start:end]
    m = re.search(r'^\t+phandle = <(0x[0-9a-fA-F]+)>;$', block, flags=re.M)
    if not m:
        raise SystemExit(f"phandle missing in node matching {node_header_re!r}")
    return m.group(1)


def get_direct_prop(dts: str, node_header_re: str, prop: str) -> str:
    start, end = find_node_block(dts, node_header_re)
    block = dts[start:end]
    m = re.search(rf'^\t+{re.escape(prop)} = <([^>]+)>;$', block, flags=re.M)
    if not m:
        raise SystemExit(f"property {prop!r} missing in node matching {node_header_re!r}")
    return m.group(1)


def next_phandles(dts: str, count: int) -> list[str]:
    used = {int(h, 16) for h in re.findall(r'\bphandle = <(0x[0-9a-fA-F]+)>;', dts)}
    base = max(used) + 1
    return [f"0x{base + idx:x}" for idx in range(count)]


def patch_chosen_and_reserved(dts: str) -> str:
    # /chosen: configure simple-framebuffer over ABL continuous splash at 0xe3940000
    bootargs_m = re.search(r'(?m)^\t\tbootargs = "([^"]+)";\n', dts)
    if not bootargs_m:
        raise SystemExit("missing bootargs in /chosen")
    bootargs = " ".join(
        tok for tok in bootargs_m.group(1).split()
        if not tok.startswith("cpufreq.default_governor=")
    )
    chosen_ph = get_phandle(dts, r'^\tchosen \{$')
    chosen_new = f"""\tchosen {{
\t\t#address-cells = <0x02>;
\t\t#size-cells = <0x02>;
\t\tranges;
\t\tbootargs = "{bootargs}";
\t\tstdout-path = "framebuffer0";
\t\tphandle = <{chosen_ph}>;

\t\tframebuffer@e3940000 {{
\t\t\tcompatible = "simple-framebuffer";
\t\t\treg = <0x00 0xe3940000 0x00 0x2b00000>;
\t\t\twidth = <0x438>;
\t\t\theight = <0x958>;
\t\t\tstride = <0x10e0>;
\t\t\tformat = "a8r8g8b8";
\t\t}};
\t}};"""
    dts = replace_node_block(dts, r'^\tchosen \{$', chosen_new)

    # /reserved-memory: fixed uncached ramoops (mem-type = <1>) + nomap cont-splash
    ramoops_ph = get_phandle(dts, r'^\t\tramoops_region \{$')
    ramoops_new = f"""\t\tramoops_region {{
\t\t\tcompatible = "ramoops";
\t\t\treg = <0x00 0x81f20000 0x00 0x400000>;
\t\t\tconsole-size = <0x200000>;
\t\t\tpmsg-size = <0x200000>;
\t\t\tmem-type = <0x01>;
\t\t\tphandle = <{ramoops_ph}>;
\t\t}};

\t\tcont-splash@e3940000 {{
\t\t\treg = <0x00 0xe3940000 0x00 0x2b00000>;
\t\t\tno-map;
\t\t}};

\t\trmtfs@e1f00000 {{
\t\t\tcompatible = "qcom,rmtfs-mem";
\t\t\treg = <0x00 0xe1f00000 0x00 0x280000>;
\t\t\tno-map;
\t\t\tqcom,client-id = <0x01>;
\t\t\tqcom,vmid = <0x0f>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tramoops_region \{$', ramoops_new)

    # /aliases: add framebuffer0 alias for stdout-path
    dts, n = re.subn(
        r'(\taliases \{\n)',
        r'\1\t\tframebuffer0 = "/chosen/framebuffer@e3940000";\n',
        dts,
        count=1,
    )
    if n != 1:
        raise SystemExit("failed to insert framebuffer0 in /aliases")
    return dts



def patch_rpmh_gcc_smmu_usb(dts: str) -> str:
    # Extract existing clock/regulator/reset/interrupt phandles before mutating nodes
    xo_board_ph = get_phandle(dts, r'^\t\t\txo_board \{$')
    pdc_ph = get_phandle(dts, r'^\t\tinterrupt-controller@b220000 \{$')
    cluster_pd_ph = get_phandle(dts, r'^\t\t\tcluster-pd \{$')
    rsc_ph = get_phandle(dts, r'^\t\trsc@17a00000 \{$')
    bcm_ph = get_phandle(dts, r'^\t\t\t\tbcm_voter \{$')
    rpmhcc_ph = get_phandle(dts, r'^\t\t\t\tclock-controller \{$')
    l2b_ph = get_phandle(dts, r'^\t\t\t\t\tregulator-pm7550-l2 \{$')
    l3b_ph = get_phandle(dts, r'^\t\t\t\t\tregulator-pm7550-l3 \{$')
    l4b_ph = get_phandle(dts, r'^\t\t\t\t\tregulator-pm7550-l4 \{$')
    l11b_ph = get_phandle(dts, r'^\t\t\t\t\tregulator-pm7550-l11 \{$')
    l22b_ph = get_phandle(dts, r'^\t\t\t\t\tregulator-pm7550-l22 \{$')

    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    gcc_clocks = get_direct_prop(dts, r'^\t\tclock-controller@100000 \{$', "clocks").split()
    # Stock: <rpmhcc 0x00 pcie0 pcie1 sleep_clk ufs_rx0 ufs_rx1 ufs_tx0 usb3_pipe>
    # Mainline qcom,milos-gcc order: xo, sleep_clk, pcie0, pcie1, ufs_rx0, ufs_rx1, ufs_tx0, usb3_pipe
    if len(gcc_clocks) != 9 or gcc_clocks[0] != rpmhcc_ph or gcc_clocks[1] != "0x00":
        raise SystemExit(f"unexpected clock-controller@100000 clocks: {gcc_clocks}")
    xo_ref = f"{gcc_clocks[0]} {gcc_clocks[1]}"
    pcie0, pcie1, sleep_clk, ufs_rx0, ufs_rx1, ufs_tx0, usb3_pipe = gcc_clocks[2:]
    gcc_prot = get_direct_prop(dts, r'^\t\tclock-controller@100000 \{$', "protected-clocks")

    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    smmu_irqs = get_direct_prop(dts, r'^\t\tapps-smmu@15000000 \{$', "interrupts")

    repeater_ph = get_phandle(dts, r'^\t\t\t\teusb2-repeater@fd00 \{$')
    hsphy_ph = get_phandle(dts, r'^\t\thsphy@88e3000 \{$')
    ssusb_ph = get_phandle(dts, r'^\t\tssusb@a600000 \{$')
    ufsphy_ph = get_phandle(dts, r'^\t\tufsphy_mem@1d80000 \{$')

    (
        ph_vph,
        ph_rpmhpd,
        ph_opp_tbl,
        ph_opp_64,
        ph_opp_128,
        ph_opp_192,
        ph_opp_256,
        ph_opp_320,
        ph_opp_384,
        ph_s1b,
        ph_s2b,
        ph_s3b,
        ph_bob,
        ph_l7b,
        ph_l8b,
        ph_l9b,
        ph_l12b,
        ph_l17b,
        ph_l18b,
        ph_l19b,
        ph_l23b,
        ph_l4f,
    ) = next_phandles(dts, 22)

    # Root fixed supply vph_pwr for RPMh regulators
    vph_node = f"""\tregulator-vph-pwr {{
\t\tcompatible = "regulator-fixed";
\t\tregulator-name = "vph_pwr";
\t\tregulator-min-microvolt = <0x387520>;
\t\tregulator-max-microvolt = <0x387520>;
\t\tregulator-always-on;
\t\tregulator-boot-on;
\t\tphandle = <{ph_vph}>;
\t}};

\tsoc {{"""
    dts, n = re.subn(r'^\tsoc \{$', vph_node, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert regulator-vph-pwr")

    # Mainline apps_rsc (flat 8-cell qcom,tcs-config, attached to cluster-pd)
    rsc_new = f"""\t\trsc@17a00000 {{
\t\t\tlabel = "apps_rsc";
\t\t\tcompatible = "qcom,rpmh-rsc";
\t\t\treg = <0x17a00000 0x10000 0x17a10000 0x10000 0x17a20000 0x10000>;
\t\t\treg-names = "drv-0", "drv-1", "drv-2";
\t\t\tinterrupts = <0x00 0x03 0x04 0x00 0x04 0x04 0x00 0x05 0x04>;
\t\t\tpower-domains = <{cluster_pd_ph}>;
\t\t\tqcom,drv-id = <0x02>;
\t\t\tqcom,tcs-offset = <0xd00>;
\t\t\tqcom,tcs-config = <0x02 0x03 0x00 0x02 0x01 0x02 0x03 0x00>;
\t\t\tphandle = <{rsc_ph}>;

\t\t\tbcm-voter {{
\t\t\t\tcompatible = "qcom,bcm-voter";
\t\t\t\tphandle = <{bcm_ph}>;
\t\t\t}};

\t\t\tclock-controller {{
\t\t\t\tcompatible = "qcom,milos-rpmh-clk";
\t\t\t\tclocks = <{xo_board_ph}>;
\t\t\t\tclock-names = "xo";
\t\t\t\t#clock-cells = <0x01>;
\t\t\t\tphandle = <{rpmhcc_ph}>;
\t\t\t}};

\t\t\tpower-controller {{
\t\t\t\tcompatible = "qcom,milos-rpmhpd";
\t\t\t\t#power-domain-cells = <0x01>;
\t\t\t\toperating-points-v2 = <{ph_opp_tbl}>;
\t\t\t\tphandle = <{ph_rpmhpd}>;

\t\t\t\topp-table {{
\t\t\t\t\tcompatible = "operating-points-v2";
\t\t\t\t\tphandle = <{ph_opp_tbl}>;

\t\t\t\t\topp-16 {{ opp-level = <0x10>; }};
\t\t\t\t\topp-56 {{ opp-level = <0x38>; }};
\t\t\t\t\topp-64 {{
\t\t\t\t\t\topp-level = <0x40>;
\t\t\t\t\t\tphandle = <{ph_opp_64}>;
\t\t\t\t\t}};
\t\t\t\t\topp-128 {{
\t\t\t\t\t\topp-level = <0x80>;
\t\t\t\t\t\tphandle = <{ph_opp_128}>;
\t\t\t\t\t}};
\t\t\t\t\topp-192 {{
\t\t\t\t\t\topp-level = <0xc0>;
\t\t\t\t\t\tphandle = <{ph_opp_192}>;
\t\t\t\t\t}};
\t\t\t\t\topp-256 {{
\t\t\t\t\t\topp-level = <0x100>;
\t\t\t\t\t\tphandle = <{ph_opp_256}>;
\t\t\t\t\t}};
\t\t\t\t\topp-320 {{
\t\t\t\t\t\topp-level = <0x140>;
\t\t\t\t\t\tphandle = <{ph_opp_320}>;
\t\t\t\t\t}};
\t\t\t\t\topp-384 {{
\t\t\t\t\t\topp-level = <0x180>;
\t\t\t\t\t\tphandle = <{ph_opp_384}>;
\t\t\t\t\t}};
\t\t\t\t\topp-416 {{ opp-level = <0x1a0>; }};
\t\t\t\t}};
\t\t\t}};

\t\t\tregulators-0 {{
\t\t\t\tcompatible = "qcom,pm7550-rpmh-regulators";
\t\t\t\tvdd-l1-supply = <{ph_s1b}>;
\t\t\t\tvdd-l2-l3-supply = <{ph_s3b}>;
\t\t\t\tvdd-l4-l5-supply = <{ph_s2b}>;
\t\t\t\tvdd-l7-supply = <{ph_s1b}>;
\t\t\t\tvdd-l8-supply = <{ph_s1b}>;
\t\t\t\tvdd-l9-l10-supply = <{ph_s1b}>;
\t\t\t\tvdd-l11-supply = <{ph_s1b}>;
\t\t\t\tvdd-l12-l14-supply = <{ph_bob}>;
\t\t\t\tvdd-l13-l16-supply = <{ph_bob}>;
\t\t\t\tvdd-l15-l17-l18-l19-l20-l21-l22-l23-supply = <{ph_bob}>;
\t\t\t\tvdd-s1-supply = <{ph_vph}>;
\t\t\t\tvdd-s2-supply = <{ph_vph}>;
\t\t\t\tvdd-s3-supply = <{ph_vph}>;
\t\t\t\tvdd-s4-supply = <{ph_vph}>;
\t\t\t\tvdd-s5-supply = <{ph_vph}>;
\t\t\t\tvdd-s6-supply = <{ph_vph}>;
\t\t\t\tvdd-bob-supply = <{ph_vph}>;
\t\t\t\tqcom,pmic-id = "b";

\t\t\t\tsmps1 {{
\t\t\t\t\tregulator-name = "vreg_s1b";
\t\t\t\t\tregulator-min-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-max-microvolt = <0x1fbd00>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tregulator-always-on;
\t\t\t\t\tphandle = <{ph_s1b}>;
\t\t\t\t}};

\t\t\t\tsmps2 {{
\t\t\t\t\tregulator-name = "vreg_s2b";
\t\t\t\t\tregulator-min-microvolt = <0x132a40>;
\t\t\t\t\tregulator-max-microvolt = <0x157c00>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tregulator-always-on;
\t\t\t\t\tphandle = <{ph_s2b}>;
\t\t\t\t}};

\t\t\t\tsmps3 {{
\t\t\t\t\tregulator-name = "vreg_s3b";
\t\t\t\t\tregulator-min-microvolt = <0xd6d80>;
\t\t\t\t\tregulator-max-microvolt = <0xfde80>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tregulator-always-on;
\t\t\t\t\tphandle = <{ph_s3b}>;
\t\t\t\t}};

\t\t\t\tldo2 {{
\t\t\t\t\tregulator-name = "vreg_l2b";
\t\t\t\t\tregulator-min-microvolt = <0xd6d80>;
\t\t\t\t\tregulator-max-microvolt = <0xdea80>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{l2b_ph}>;
\t\t\t\t}};

\t\t\t\tldo3 {{
\t\t\t\t\tregulator-name = "vreg_l3b";
\t\t\t\t\tregulator-min-microvolt = <0xd6d80>;
\t\t\t\t\tregulator-max-microvolt = <0xdea80>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{l3b_ph}>;
\t\t\t\t}};

\t\t\t\tldo4 {{
\t\t\t\t\tregulator-name = "vreg_l4b";
\t\t\t\t\tregulator-min-microvolt = <0x124f80>;
\t\t\t\t\tregulator-max-microvolt = <0x124f80>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{l4b_ph}>;
\t\t\t\t}};

\t\t\t\tbob {{
\t\t\t\t\tregulator-name = "vreg_bob";
\t\t\t\t\tregulator-min-microvolt = <0x2de600>;
\t\t\t\t\tregulator-max-microvolt = <0x3c6cc0>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_bob}>;
\t\t\t\t}};

\t\t\t\tldo7 {{
\t\t\t\t\tregulator-name = "vreg_l7b";
\t\t\t\t\tregulator-min-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-max-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l7b}>;
\t\t\t\t}};

\t\t\t\tldo8 {{
\t\t\t\t\tregulator-name = "vreg_l8b";
\t\t\t\t\tregulator-min-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-max-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l8b}>;
\t\t\t\t}};

\t\t\t\tldo9 {{
\t\t\t\t\tregulator-name = "vreg_l9b";
\t\t\t\t\tregulator-min-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-max-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l9b}>;
\t\t\t\t}};

\t\t\t\tldo11 {{
\t\t\t\t\tregulator-name = "vreg_l11b";
\t\t\t\t\tregulator-min-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-max-microvolt = <0x1b7740>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{l11b_ph}>;
\t\t\t\t}};

\t\t\t\tldo12 {{
\t\t\t\t\tregulator-name = "vreg_l12b";
\t\t\t\t\tregulator-min-microvolt = <0x2d0b40>;
\t\t\t\t\tregulator-max-microvolt = <0x2d0b40>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l12b}>;
\t\t\t\t}};

\t\t\t\tldo17 {{
\t\t\t\t\tregulator-name = "vreg_l17b";
\t\t\t\t\tregulator-min-microvolt = <0x2f5d00>;
\t\t\t\t\tregulator-max-microvolt = <0x2f5d00>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l17b}>;
\t\t\t\t}};

\t\t\t\tldo18 {{
\t\t\t\t\tregulator-name = "vreg_l18b";
\t\t\t\t\tregulator-min-microvolt = <0x2ab980>;
\t\t\t\t\tregulator-max-microvolt = <0x2ab980>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tregulator-always-on;
\t\t\t\t\tphandle = <{ph_l18b}>;
\t\t\t\t}};

\t\t\t\tldo19 {{
\t\t\t\t\tregulator-name = "vreg_l19b";
\t\t\t\t\tregulator-min-microvolt = <0x2dc6c0>;
\t\t\t\t\tregulator-max-microvolt = <0x2dc6c0>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l19b}>;
\t\t\t\t}};

\t\t\t\tldo22 {{
\t\t\t\t\tregulator-name = "vreg_l22b";
\t\t\t\t\tregulator-min-microvolt = <0x324b00>;
\t\t\t\t\tregulator-max-microvolt = <0x324b00>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{l22b_ph}>;
\t\t\t\t}};

\t\t\t\tldo23 {{
\t\t\t\t\tregulator-name = "vreg_l23b";
\t\t\t\t\tregulator-min-microvolt = <0x2dc6c0>;
\t\t\t\t\tregulator-max-microvolt = <0x2dc6c0>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l23b}>;
\t\t\t\t}};
\t\t\t}};

\t\t\tregulators-2 {{
\t\t\t\tcompatible = "qcom,pmr735b-rpmh-regulators";
\t\t\t\tvdd-l4-supply = <{ph_s1b}>;
\t\t\t\tqcom,pmic-id = "f";

\t\t\t\tldo4 {{
\t\t\t\t\tregulator-name = "vreg_l4f";
\t\t\t\t\tregulator-min-microvolt = <0x19f0a0>;
\t\t\t\t\tregulator-max-microvolt = <0x1dc160>;
\t\t\t\t\tregulator-initial-mode = <0x03>;
\t\t\t\t\tphandle = <{ph_l4f}>;
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\trsc@17a00000 \{$', rsc_new)
    dts = replace_node_block(dts, r'^\t\tcluster-device \{$', "")

    # Mainline qcom,milos-gcc
    gcc_new = f"""\t\tclock-controller@100000 {{
\t\t\tcompatible = "qcom,milos-gcc";
\t\t\treg = <0x100000 0x1f4200>;
\t\t\tclocks = <{xo_ref} {sleep_clk} {pcie0} {pcie1} {ufsphy_ph} 0x00 {ufsphy_ph} 0x01 {ufsphy_ph} 0x02 {usb3_pipe}>;
\t\t\tpower-domains = <{ph_rpmhpd} 0x00>;
\t\t\t#clock-cells = <0x01>;
\t\t\t#reset-cells = <0x01>;
\t\t\t#power-domain-cells = <0x01>;
\t\t\tprotected-clocks = <{gcc_prot}>;
\t\t\tphandle = <{gcc_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tclock-controller@100000 \{$', gcc_new)

    # Mainline qcom,milos-smmu-500 (drop QCOM TBU subnodes / custom properties)
    smmu_new = f"""\t\tapps-smmu@15000000 {{
\t\t\tcompatible = "qcom,milos-smmu-500", "qcom,smmu-500", "arm,mmu-500";
\t\t\treg = <0x15000000 0x100000>;
\t\t\t#iommu-cells = <0x02>;
\t\t\t#global-interrupts = <0x01>;
\t\t\tinterrupts = <{smmu_irqs}>;
\t\t\tdma-coherent;
\t\t\tstatus = "okay";
\t\t\tphandle = <{smmu_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tapps-smmu@15000000 \{$', smmu_new)

    # PMIV0104 sits at SPMI USID 0x07 on A059P (DTBO entry 65 overrode QRD 0x08)
    s, e = find_node_block(dts, r'^\t\t\tqcom,pmiv0104@8 \{$')
    pmiv_block = dts[s:e]
    pmiv_block = pmiv_block.replace("reg = <0x08 0x00>;", "reg = <0x07 0x00>;", 1)
    pmiv_block = re.sub(
        r'(interrupts = <)([^>]+)(>;)',
        lambda m: m.group(1) + re.sub(r'\b0x08\b', '0x07', m.group(2)) + m.group(3),
        pmiv_block,
    )
    rep_new = f"""\t\t\t\teusb2-repeater@fd00 {{
\t\t\t\t\tcompatible = "qcom,pmiv0104-eusb2-repeater";
\t\t\t\t\treg = <0xfd00>;
\t\t\t\t\t#phy-cells = <0x00>;
\t\t\t\t\tvdd18-supply = <{ph_l7b}>;
\t\t\t\t\tvdd3-supply = <{ph_l17b}>;
\t\t\t\t\tqcom,tune-res-fsdif = [05];
\t\t\t\t\tqcom,tune-usb2-amplitude = [06];
\t\t\t\t\tqcom,tune-usb2-disc-thres = [01];
\t\t\t\t\tqcom,tune-usb2-preem = [06];
\t\t\t\t\tqcom,squelch-detector-bp = <0xfffffc18>;
\t\t\t\t\tphandle = <{repeater_ph}>;
\t\t\t\t}};"""
    pmiv_block = replace_node_block(pmiv_block, r'^\t\t\t\teusb2-repeater@fd00 \{$', rep_new)
    dts = dts[:s] + pmiv_block + dts[e:]

    # Mainline eUSB2 HS PHY
    hsphy_new = f"""\t\thsphy@88e3000 {{
\t\t\tcompatible = "qcom,milos-snps-eusb2-phy", "qcom,sm8550-snps-eusb2-phy";
\t\t\treg = <0x88e3000 0x154>;
\t\t\t#phy-cells = <0x00>;
\t\t\tclocks = <{rpmhcc_ph} 0x00>;
\t\t\tclock-names = "ref";
\t\t\tresets = <{gcc_ph} 0x11>;
\t\t\tvdd-supply = <{l2b_ph}>;
\t\t\tvdda12-supply = <{l4b_ph}>;
\t\t\tphys = <{repeater_ph}>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{hsphy_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\thsphy@88e3000 \{$', hsphy_new)

    # Flat mainline USB 2.0 High-Speed peripheral controller (no interconnects / no role-switch)
    ssusb_new = f"""\t\tssusb@a600000 {{
\t\t\tcompatible = "qcom,milos-dwc3", "qcom,snps-dwc3";
\t\t\treg = <0xa600000 0xfc000>;
\t\t\tclocks = <{gcc_ph} 0x12 {gcc_ph} 0x90 {gcc_ph} 0x0a {gcc_ph} 0x95 {gcc_ph} 0x92 {rpmhcc_ph} 0x00>;
\t\t\tclock-names = "cfg_noc", "core", "iface", "sleep", "mock_utmi", "xo";
\t\t\tassigned-clocks = <{gcc_ph} 0x92 {gcc_ph} 0x90>;
\t\t\tassigned-clock-rates = <0x124f800 0xbebc200>;
\t\t\tinterrupts-extended = <0x01 0x00 0x15a 0x04 0x01 0x00 0x15e 0x04 {pdc_ph} 0x0e 0x03 {pdc_ph} 0x0f 0x03 {pdc_ph} 0x19 0x04>;
\t\t\tinterrupt-names = "dwc_usb3", "pwr_event", "dp_hs_phy_irq", "dm_hs_phy_irq", "ss_phy_irq";
\t\t\tiommus = <{smmu_ph} 0x40 0x00>;
\t\t\tpower-domains = <{gcc_ph} 0x06>;
\t\t\trequired-opps = <{ph_opp_256}>;
\t\t\tresets = <{gcc_ph} 0x16>;
\t\t\tphys = <{hsphy_ph}>;
\t\t\tphy-names = "usb2-phy";
\t\t\tsnps,dis-u1-entry-quirk;
\t\t\tsnps,dis-u2-entry-quirk;
\t\t\tsnps,dis_enblslpm_quirk;
\t\t\tsnps,dis_u2_susphy_quirk;
\t\t\tsnps,dis_u3_susphy_quirk;
\t\t\tsnps,has-lpm-erratum;
\t\t\tsnps,hird-threshold = [00];
\t\t\tsnps,is-utmi-l1-suspend;
\t\t\tsnps,parkmode-disable-ss-quirk;
\t\t\ttx-fifo-resize;
\t\t\tdma-coherent;
\t\t\tstatus = "okay";
\t\t\tqcom,select-utmi-as-pipe-clk;
\t\t\tdr_mode = "peripheral";
\t\t\tmaximum-speed = "high-speed";
\t\t\tphandle = <{ssusb_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tssusb@a600000 \{$', ssusb_new)
    for legacy_re in (
        r'^\t\tssphy@88e8000 \{$',
        r'^\t\tclock-controller@0 \{$',
    ):
        if re.search(legacy_re, dts, flags=re.M):
            dts = replace_node_block(dts, legacy_re, "")
    return dts



def patch_interconnects(dts: str) -> str:
    # Mainline bcm-voter emitted by patch_rpmh_gcc_smmu_usb under rsc@17a00000
    apps_bcm_ph = get_phandle(dts, r'^\t\t\tbcm-voter \{$')

    # Drop legacy 1-cell interconnect references from untouched stock nodes before
    # switching the NoCs to #interconnect-cells = <2> so fw_devlink never parses
    # misaligned stock phandle tuples.
    dts = re.sub(r'(?m)^\t+interconnects?(?:-names)? = [^;]+;\n', '', dts)

    nocs = [
        (r'^\t\tinterconnect@0 \{$', "interconnect@0", "qcom,milos-clk-virt"),
        (r'^\t\tinterconnect@1 \{$', "interconnect@1", "qcom,milos-mc-virt"),
        (r'^\t\tinterconnect@1400000 \{$', "interconnect@1400000", "qcom,milos-mmss-noc"),
        (r'^\t\tinterconnect@1500000 \{$', "interconnect@1500000", "qcom,milos-cnoc-main"),
        (r'^\t\tinterconnect@1600000 \{$', "interconnect@1600000", "qcom,milos-cnoc-cfg"),
        (r'^\t\tinterconnect@1680000 \{$', "interconnect@1680000", "qcom,milos-system-noc"),
        (r'^\t\tinterconnect@16C0000 \{$', "interconnect@16C0000", "qcom,milos-pcie-anoc"),
        (r'^\t\tinterconnect@16E0000 \{$', "interconnect@16E0000", "qcom,milos-aggre1-noc"),
        (r'^\t\tinterconnect@1700000 \{$', "interconnect@1700000", "qcom,milos-aggre2-noc"),
        (r'^\t\tinterconnect@24100000 \{$', "interconnect@24100000", "qcom,milos-gem-noc"),
        (r'^\t\tinterconnect@3C40000 \{$', "interconnect@3C40000", "qcom,milos-lpass-ag-noc"),
        (r'^\t\tinterconnect@320C0000 \{$', "interconnect@320C0000", "qcom,milos-nsp-noc"),
    ]
    for hdr_re, node_name, compat in nocs:
        ph = get_phandle(dts, hdr_re)
        # Omit reg/clocks so icc-rpmh enters skip_qos_config and avoids touching
        # unclocked NoC QoS MMIO while still enabling RPMh BCM voting.
        noc_new = f"""\t\t{node_name} {{
\t\t\tcompatible = "{compat}";
\t\t\t#interconnect-cells = <0x02>;
\t\t\tqcom,bcm-voters = <{apps_bcm_ph}>;
\t\t\tphandle = <{ph}>;
\t\t}};"""
        dts = replace_node_block(dts, hdr_re, noc_new)
    return dts



def patch_tlmm_and_display(dts: str) -> str:
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f000000 \{$')
    pdc_ph = get_phandle(dts, r'^\t\tinterrupt-controller@b220000 \{$')
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    rpmhpd_ph = get_phandle(dts, r'^\t\t\tpower-controller \{$')
    mmss_noc_ph = get_phandle(dts, r'^\t\tinterconnect@1400000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    cnoc_main_ph = get_phandle(dts, r'^\t\tinterconnect@1500000 \{$')
    opp_64 = get_phandle(dts, r'^\t\t\t\t\topp-64 \{$')
    opp_128 = get_phandle(dts, r'^\t\t\t\t\topp-128 \{$')
    opp_192 = get_phandle(dts, r'^\t\t\t\t\topp-192 \{$')
    opp_256 = get_phandle(dts, r'^\t\t\t\t\topp-256 \{$')
    opp_320 = get_phandle(dts, r'^\t\t\t\t\topp-320 \{$')
    opp_384 = get_phandle(dts, r'^\t\t\t\t\topp-384 \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    gcc_clocks = get_direct_prop(dts, r'^\t\tclock-controller@100000 \{$', "clocks").split()
    sleep_clk = gcc_clocks[2]
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    dispcc_ph = get_phandle(dts, r'^\t\tclock-controller@af00000 \{$')
    l2b_ph = get_phandle(dts, r'^\t\t\t\tldo2 \{$')
    l4b_ph = get_phandle(dts, r'^\t\t\t\tldo4 \{$')
    l9b_ph = get_phandle(dts, r'^\t\t\t\tldo9 \{$')
    l19b_ph = get_phandle(dts, r'^\t\t\t\tldo19 \{$')

    (
        ph_vddic,
        ph_dsi_act,
        ph_dsi_sus,
        ph_te_act,
        ph_te_sus,
        ph_mdss,
        ph_dpu_out,
        ph_mdp_opp,
        ph_dsi0_in,
        ph_dsi0_out,
        ph_dsi_opp,
        ph_dsi0_phy,
        ph_panel_in,
    ) = next_phandles(dts, 13)

    vddic_node = f"""\tregulator-vddic-1v8-t0 {{
\t\tcompatible = "regulator-fixed";
\t\tregulator-name = "vddic_1v8_t0";
\t\tgpio = <{tlmm_ph} 0x6d 0x00>;
\t\tenable-active-high;
\t\tregulator-boot-on;
\t\tphandle = <{ph_vddic}>;
\t}};

\tsoc {{"""
    dts, n = re.subn(r'^\tsoc \{$', vddic_node, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert regulator-vddic-1v8-t0")

    tlmm_hdr_re = (
        r'^\t\tpinctrl@f000000 \{\n'
        r'\t\t\tcompatible = "qcom,volcano-pinctrl";\n'
        r'[\s\S]*?'
        rf'\t\t\tphandle = <{re.escape(tlmm_ph)}>;$'
    )
    tlmm_hdr_new = f"""\t\tpinctrl@f100000 {{
\t\t\tcompatible = "qcom,milos-tlmm";
\t\t\treg = <0xf100000 0x300000>;
\t\t\tinterrupts = <0x00 0xd0 0x04>;
\t\t\tgpio-controller;
\t\t\t#gpio-cells = <0x02>;
\t\t\tinterrupt-controller;
\t\t\t#interrupt-cells = <0x02>;
\t\t\tgpio-ranges = <{tlmm_ph} 0x00 0x00 0xa8>;
\t\t\twakeup-parent = <{pdc_ph}>;
\t\t\tgpio-reserved-ranges = <0x0d 0x01 0x3f 0x02>;
\t\t\tphandle = <{tlmm_ph}>;

\t\t\tsde-dsi-active-state {{
\t\t\t\tpins = "gpio12";
\t\t\t\tfunction = "gpio";
\t\t\t\tdrive-strength = <0x08>;
\t\t\t\tbias-disable;
\t\t\t\tphandle = <{ph_dsi_act}>;
\t\t\t}};

\t\t\tsde-dsi-suspend-state {{
\t\t\t\tpins = "gpio12";
\t\t\t\tfunction = "gpio";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-down;
\t\t\t\tphandle = <{ph_dsi_sus}>;
\t\t\t}};

\t\t\tsde-te-active-state {{
\t\t\t\tpins = "gpio129";
\t\t\t\tfunction = "mdp_vsync";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-down;
\t\t\t\tphandle = <{ph_te_act}>;
\t\t\t}};

\t\t\tsde-te-suspend-state {{
\t\t\t\tpins = "gpio129";
\t\t\t\tfunction = "mdp_vsync";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-down;
\t\t\t\tphandle = <{ph_te_sus}>;
\t\t\t}};"""
    dts, n = re.subn(tlmm_hdr_re, tlmm_hdr_new, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to convert pinctrl@f000000 to qcom,milos-tlmm")

    dispcc_new = f"""\t\tclock-controller@af00000 {{
\t\t\tcompatible = "qcom,milos-dispcc";
\t\t\treg = <0xaf00000 0x20000>;
\t\t\tclocks = <{rpmhcc_ph} 0x00 {sleep_clk} {gcc_ph} 0x16 {gcc_ph} 0x17 {ph_dsi0_phy} 0x00 {ph_dsi0_phy} 0x01 0x00 0x00>;
\t\t\t#clock-cells = <0x01>;
\t\t\t#reset-cells = <0x01>;
\t\t\t#power-domain-cells = <0x01>;
\t\t\tphandle = <{dispcc_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tclock-controller@af00000 \{$', dispcc_new)

    for legacy_re in (
        r'^\t\tqcom,gdsc@af09000 \{$',
        r'^\t\tqcom,gdsc@af0b000 \{$',
        r'^\t\tqcom,sde_rscc@af20000 \{$',
        r'^\t\trsc@af20000 \{$',
        r'^\t\tqcom,mdss_dsi_ctrl0@ae94000 \{$',
        r'^\t\tqcom,mdss_dsi_phy0@ae95500 \{$',
        r'^\t\tqcom,msm-ext-disp \{$',
        r'^\t\tqcom,dp_display@ae154000 \{$',
        r'^\t\tqcom,smmu_sde_unsec_cb \{$',
        r'^\t\tqcom,smmu_sde_sec_cb \{$',
    ):
        if re.search(legacy_re, dts, flags=re.M):
            dts = replace_node_block(dts, legacy_re, "")

    mdss_new = f"""\t\tdisplay-subsystem@ae00000 {{
\t\t\tcompatible = "qcom,milos-mdss";
\t\t\treg = <0xae00000 0x1000>;
\t\t\treg-names = "mdss";
\t\t\tinterrupts = <0x00 0x53 0x04>;
\t\t\tclocks = <{dispcc_ph} 0x03 {gcc_ph} 0x18 {dispcc_ph} 0x18>;
\t\t\tresets = <{dispcc_ph} 0x00>;
\t\t\tinterconnects = <{mmss_noc_ph} 0x03 0x07 {mc_virt_ph} 0x01 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_main_ph} 0x03 0x03>;
\t\t\tinterconnect-names = "mdp0-mem", "cpu-cfg";
\t\t\tpower-domains = <{dispcc_ph} 0x00>;
\t\t\tiommus = <{smmu_ph} 0x1c00 0x02>;
\t\t\tinterrupt-controller;
\t\t\t#interrupt-cells = <0x01>;
\t\t\t#address-cells = <0x01>;
\t\t\t#size-cells = <0x01>;
\t\t\tranges;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ph_mdss}>;

\t\t\tdisplay-controller@ae01000 {{
\t\t\t\tcompatible = "qcom,milos-dpu";
\t\t\t\treg = <0xae01000 0x8f000 0xaeb0000 0x3000>;
\t\t\t\treg-names = "mdp", "vbif";
\t\t\t\tinterrupts-extended = <{ph_mdss} 0x00>;
\t\t\t\tclocks = <{gcc_ph} 0x18 {dispcc_ph} 0x03 {dispcc_ph} 0x1b {dispcc_ph} 0x18 {dispcc_ph} 0x22>;
\t\t\t\tclock-names = "nrt_bus", "iface", "lut", "core", "vsync";
\t\t\t\tassigned-clocks = <{dispcc_ph} 0x22>;
\t\t\t\tassigned-clock-rates = <0x124f800>;
\t\t\t\toperating-points-v2 = <{ph_mdp_opp}>;
\t\t\t\tpower-domains = <{rpmhpd_ph} 0x00>;

\t\t\t\tports {{
\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t#size-cells = <0x00>;

\t\t\t\t\tport@0 {{
\t\t\t\t\t\treg = <0x00>;

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tremote-endpoint = <{ph_dsi0_in}>;
\t\t\t\t\t\t\tphandle = <{ph_dpu_out}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\topp-table {{
\t\t\t\t\tcompatible = "operating-points-v2";
\t\t\t\t\tphandle = <{ph_mdp_opp}>;

\t\t\t\t\topp-200000000 {{ opp-hz = /bits/ 64 <200000000>; required-opps = <{opp_64}>; }};
\t\t\t\t\topp-342000000 {{ opp-hz = /bits/ 64 <342000000>; required-opps = <{opp_128}>; }};
\t\t\t\t\topp-402000000 {{ opp-hz = /bits/ 64 <402000000>; required-opps = <{opp_192}>; }};
\t\t\t\t\topp-535000000 {{ opp-hz = /bits/ 64 <535000000>; required-opps = <{opp_256}>; }};
\t\t\t\t\topp-600000000 {{ opp-hz = /bits/ 64 <600000000>; required-opps = <{opp_320}>; }};
\t\t\t\t\topp-630000000 {{ opp-hz = /bits/ 64 <630000000>; required-opps = <{opp_384}>; }};
\t\t\t\t}};
\t\t\t}};

\t\t\tdsi@ae94000 {{
\t\t\t\tcompatible = "qcom,milos-dsi-ctrl", "qcom,mdss-dsi-ctrl";
\t\t\t\treg = <0xae94000 0x1000>;
\t\t\t\treg-names = "dsi_ctrl";
\t\t\t\tinterrupts-extended = <{ph_mdss} 0x04>;
\t\t\t\tclocks = <{dispcc_ph} 0x05 {dispcc_ph} 0x08 {dispcc_ph} 0x1d {dispcc_ph} 0x15 {dispcc_ph} 0x03 {gcc_ph} 0x18>;
\t\t\t\tclock-names = "byte", "byte_intf", "pixel", "core", "iface", "bus";
\t\t\t\tassigned-clocks = <{dispcc_ph} 0x06 {dispcc_ph} 0x1e>;
\t\t\t\tassigned-clock-parents = <{ph_dsi0_phy} 0x00 {ph_dsi0_phy} 0x01>;
\t\t\t\toperating-points-v2 = <{ph_dsi_opp}>;
\t\t\t\tpower-domains = <{rpmhpd_ph} 0x00>;
\t\t\t\tphys = <{ph_dsi0_phy}>;
\t\t\t\tphy-names = "dsi";
\t\t\t\tvdda-supply = <{l4b_ph}>;
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;
\t\t\t\tstatus = "okay";

\t\t\t\tpanel@0 {{
\t\t\t\t\tcompatible = "nothing,asteroids-pro-rm69220", "raydium,rm69220";
\t\t\t\t\treg = <0x00>;
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x0c 0x01>;
\t\t\t\t\tvddio-supply = <{l9b_ph}>;
\t\t\t\t\tvddic-supply = <{ph_vddic}>;
\t\t\t\t\tvci-supply = <{l19b_ph}>;
\t\t\t\t\tpinctrl-0 = <{ph_dsi_act} {ph_te_act}>;
\t\t\t\t\tpinctrl-1 = <{ph_dsi_sus} {ph_te_sus}>;
\t\t\t\t\tpinctrl-names = "default", "sleep";

\t\t\t\t\tport {{
\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tremote-endpoint = <{ph_dsi0_out}>;
\t\t\t\t\t\t\tphandle = <{ph_panel_in}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tports {{
\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t#size-cells = <0x00>;

\t\t\t\t\tport@0 {{
\t\t\t\t\t\treg = <0x00>;

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tremote-endpoint = <{ph_dpu_out}>;
\t\t\t\t\t\t\tphandle = <{ph_dsi0_in}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};

\t\t\t\t\tport@1 {{
\t\t\t\t\t\treg = <0x01>;

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tremote-endpoint = <{ph_panel_in}>;
\t\t\t\t\t\t\tdata-lanes = <0x00 0x01 0x02 0x03>;
\t\t\t\t\t\t\tphandle = <{ph_dsi0_out}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\topp-table {{
\t\t\t\t\tcompatible = "operating-points-v2";
\t\t\t\t\tphandle = <{ph_dsi_opp}>;

\t\t\t\t\topp-187500000 {{ opp-hz = /bits/ 64 <187500000>; required-opps = <{opp_64}>; }};
\t\t\t\t\topp-300000000 {{ opp-hz = /bits/ 64 <300000000>; required-opps = <{opp_128}>; }};
\t\t\t\t\topp-358000000 {{ opp-hz = /bits/ 64 <358000000>; required-opps = <{opp_192}>; }};
\t\t\t\t}};
\t\t\t}};

\t\t\tphy@ae95000 {{
\t\t\t\tcompatible = "qcom,milos-dsi-phy-4nm";
\t\t\t\treg = <0xae95000 0x200 0xae95200 0x300 0xae95500 0x400>;
\t\t\t\treg-names = "dsi_phy", "dsi_phy_lane", "dsi_pll";
\t\t\t\tclocks = <{dispcc_ph} 0x03 {rpmhcc_ph} 0x00>;
\t\t\t\tclock-names = "iface", "ref";
\t\t\t\tvdds-supply = <{l2b_ph}>;
\t\t\t\t#clock-cells = <0x01>;
\t\t\t\t#phy-cells = <0x00>;
\t\t\t\tstatus = "okay";
\t\t\t\tphandle = <{ph_dsi0_phy}>;
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,mdss_mdp@ae00000 \{$', mdss_new)
    dts = dts.replace('"/soc/pinctrl@f000000', '"/soc/pinctrl@f100000')
    return dts



def get_reg_phandle(dts: str, reg_name: str) -> str:
    m = re.search(rf'regulator-name = "{re.escape(reg_name)}";[\s\S]*?\bphandle = <([^>]+)>;', dts)
    if not m:
        raise SystemExit(f"failed to find regulator phandle for {reg_name}")
    return m.group(1)


def patch_ufs(dts: str) -> str:
    """Enable mainline TCSR, UFS QMP PHY, inline crypto engine, and UFS HC."""
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    aggre1_ph = get_phandle(dts, r'^\t\tinterconnect@16E0000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    tcsr_ph = get_phandle(dts, r'^\t\tclock-controller@1f40000 \{$')
    ufsphy_ph = get_phandle(dts, r'^\t\tufsphy_mem@1d80000 \{$')
    ufshc_ph = get_phandle(dts, r'^\t\tufshc@1d84000 \{$')
    opp_64_ph = get_phandle(dts, r'^\t\t\t\t\topp-64 \{$')
    opp_128_ph = get_phandle(dts, r'^\t\t\t\t\topp-128 \{$')
    opp_256_ph = get_phandle(dts, r'^\t\t\t\t\topp-256 \{$')
    l2b_ph = get_reg_phandle(dts, "vreg_l2b")
    l4b_ph = get_reg_phandle(dts, "vreg_l4b")
    l12b_ph = get_reg_phandle(dts, "vreg_l12b")
    l4f_ph = get_reg_phandle(dts, "vreg_l4f")
    ph_ice, ph_ufs_opp = next_phandles(dts, 2)

    tcsr_new = f"""\t\tclock-controller@1fc0000 {{
\t\t\tcompatible = "qcom,milos-tcsr", "syscon";
\t\t\treg = <0x1fc0000 0xa0000>;
\t\t\tclocks = <{rpmhcc_ph} 0x00>;
\t\t\t#clock-cells = <0x01>;
\t\t\t#reset-cells = <0x01>;
\t\t\tphandle = <{tcsr_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tclock-controller@1f40000 \{$', tcsr_new)
    dts = replace_node_block(dts, r'^\t\tsyscon@1fc0000 \{$', "")

    ufsphy_new = f"""\t\tphy@1d80000 {{
\t\t\tcompatible = "qcom,milos-qmp-ufs-phy";
\t\t\treg = <0x1d80000 0x2000>;
\t\t\tclocks = <{rpmhcc_ph} 0x00 {gcc_ph} 0x83 {tcsr_ph} 0x02>;
\t\t\tclock-names = "ref", "ref_aux", "qref";
\t\t\tresets = <{ufshc_ph} 0x00>;
\t\t\treset-names = "ufsphy";
\t\t\tpower-domains = <{gcc_ph} 0x05>;
\t\t\tvdda-phy-supply = <{l2b_ph}>;
\t\t\tvdda-pll-supply = <{l4b_ph}>;
\t\t\t#clock-cells = <0x01>;
\t\t\t#phy-cells = <0x00>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ufsphy_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tufsphy_mem@1d80000 \{$', ufsphy_new)

    ufshc_new = f"""\t\tcrypto@1d88000 {{
\t\t\tcompatible = "qcom,milos-inline-crypto-engine", "qcom,inline-crypto-engine";
\t\t\treg = <0x1d88000 0x18000>;
\t\t\tclocks = <{gcc_ph} 0x80 {gcc_ph} 0x7c>;
\t\t\tclock-names = "core", "iface";
\t\t\tpower-domains = <{gcc_ph} 0x04>;
\t\t\tphandle = <{ph_ice}>;
\t\t}};

\t\tufshc@1d84000 {{
\t\t\tcompatible = "qcom,milos-ufshc", "qcom,ufshc", "jedec,ufs-2.0";
\t\t\treg = <0x1d84000 0x3000>;
\t\t\tinterrupts = <0x00 0x109 0x04>;
\t\t\tclocks = <{gcc_ph} 0x7d {gcc_ph} 0x08 {gcc_ph} 0x7c {gcc_ph} 0x8c {tcsr_ph} 0x03 {gcc_ph} 0x8a {gcc_ph} 0x86 {gcc_ph} 0x88>;
\t\t\tclock-names = "core_clk", "bus_aggr_clk", "iface_clk", "core_clk_unipro", "ref_clk", "tx_lane0_sync_clk", "rx_lane0_sync_clk", "rx_lane1_sync_clk";
\t\t\tresets = <{gcc_ph} 0x15>;
\t\t\treset-names = "rst";
\t\t\tinterconnects = <{aggre1_ph} 0x01 0x07 {mc_virt_ph} 0x01 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x17 0x03>;
\t\t\tinterconnect-names = "ufs-ddr", "cpu-ufs";
\t\t\tpower-domains = <{gcc_ph} 0x04>;
\t\t\trequired-opps = <{opp_256_ph}>;
\t\t\toperating-points-v2 = <{ph_ufs_opp}>;
\t\t\tiommus = <{smmu_ph} 0x60 0x00>;
\t\t\tdma-coherent;
\t\t\tlanes-per-direction = <0x02>;
\t\t\tqcom,ice = <{ph_ice}>;
\t\t\tphys = <{ufsphy_ph}>;
\t\t\tphy-names = "ufsphy";
\t\t\t#reset-cells = <0x01>;
\t\t\treset-gpios = <{tlmm_ph} 0xa7 0x01>;
\t\t\tvcc-supply = <{l12b_ph}>;
\t\t\tvcc-max-microamp = <0xc3500>;
\t\t\tvccq2-supply = <{l4f_ph}>;
\t\t\tvccq2-max-microamp = <0xb71b0>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ufshc_ph}>;

\t\t\topp-table {{
\t\t\t\tcompatible = "operating-points-v2";
\t\t\t\tphandle = <{ph_ufs_opp}>;

\t\t\t\topp-75000000 {{
\t\t\t\t\topp-hz = <0x00 0x47868c0 0x00 0x00 0x00 0x00 0x00 0x47868c0 0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00>;
\t\t\t\t\trequired-opps = <{opp_64_ph}>;
\t\t\t\t}};

\t\t\t\topp-150000000 {{
\t\t\t\t\topp-hz = <0x00 0x8f0d180 0x00 0x00 0x00 0x00 0x00 0x8f0d180 0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00>;
\t\t\t\t\trequired-opps = <{opp_128_ph}>;
\t\t\t\t}};

\t\t\t\topp-300000000 {{
\t\t\t\t\topp-hz = <0x00 0x11e1a300 0x00 0x00 0x00 0x00 0x00 0x11e1a300 0x00 0x00 0x00 0x00 0x00 0x00 0x00 0x00>;
\t\t\t\t\trequired-opps = <{opp_256_ph}>;
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tufshc@1d84000 \{$', ufshc_new)

    dts = dts.replace('"/soc/clock-controller@1f40000"', '"/soc/clock-controller@1fc0000"')
    dts = dts.replace('"/soc/syscon@1fc0000"', '"/soc/clock-controller@1fc0000"')
    dts = dts.replace('"/soc/ufsphy_mem@1d80000"', '"/soc/phy@1d80000"')
    return dts



def patch_wpss_wlan(dts: str) -> str:
    """Enable mainline WPSS remoteproc and WCN6750 AHB WLAN (ath11k_ahb)."""
    intc_ph = get_phandle(dts, r'^\t\tinterrupt-controller@17100000 \{$')
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    rpmhpd_ph = get_phandle(dts, r'^\t\t\tpower-controller \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    ipcc_ph = get_phandle(dts, r'^\t\tqcom,ipcc@405000 \{$')
    wpss_mem_ph = get_phandle(dts, r'^\t\twpss_region@9bb00000 \{$')
    aoss_qmp_ph = get_phandle(dts, r'^\t\tpower-controller@c300000 \{$')
    m_wpss_smp2p = re.search(r'^\t\tqcom,smp2p-wpss \{[\s\S]*?^\t\t\};', dts, re.M)
    if not m_wpss_smp2p:
        raise SystemExit("failed to find qcom,smp2p-wpss block")
    wpss_smp2p_blk = m_wpss_smp2p.group(0)
    wpss_out_ph = get_phandle(wpss_smp2p_blk, r'^\t\t\tmaster-kernel \{$')
    wpss_in_ph = get_phandle(wpss_smp2p_blk, r'^\t\t\tslave-kernel \{$')
    wpss_ph = get_phandle(dts, r'^\t\tremoteproc-wpss@9bb00000 \{$')
    ph_wlan_smp2p_out, ph_wifi = next_phandles(dts, 2)

    # Keep WCN6750 2.2V IPA/RFA rail powered (pmr735b GPIO 1)
    dts, n = re.subn(
        r'(\t\tpm3001a-s1j \{[\s\S]*?)(\t\t\tphandle = <[^>]+>;)',
        r'\1\t\t\tregulator-always-on;\n\t\t\tregulator-boot-on;\n\2',
        dts,
        count=1,
    )
    if n != 1:
        raise SystemExit("failed to enable always-on on pm3001a-s1j")

    # Add WLAN outbound smp2p entry inside qcom,smp2p-wpss
    dts, n = re.subn(
        r'(\t\tqcom,smp2p-wpss \{[\s\S]*?\t\t\tslave-kernel \{[\s\S]*?\t\t\t\};)',
        rf"""\1

\t\t\twlan-ap-to-wpss {{
\t\t\t\tqcom,entry-name = "wlan";
\t\t\t\t#qcom,smem-state-cells = <0x01>;
\t\t\t\tphandle = <{ph_wlan_smp2p_out}>;
\t\t\t}};""",
        dts,
        count=1,
    )
    if n != 1:
        raise SystemExit("failed to add wlan-ap-to-wpss under qcom,smp2p-wpss")

    irqs = " ".join(f"0x00 0x{0x300 + i:03x} 0x01" for i in range(32))
    wpss_wifi_new = f"""\t\tremoteproc@8a00000 {{
\t\t\tcompatible = "qcom,milos-wpss-pas";
\t\t\treg = <0x8a00000 0x10000>;
\t\t\tinterrupts-extended = <{intc_ph} 0x00 0x243 0x01 {wpss_in_ph} 0x00 0x01 {wpss_in_ph} 0x01 0x01 {wpss_in_ph} 0x02 0x01 {wpss_in_ph} 0x03 0x01 {wpss_in_ph} 0x07 0x01>;
\t\t\tinterrupt-names = "wdog", "fatal", "ready", "handover", "stop-ack", "shutdown-ack";
\t\t\tclocks = <{rpmhcc_ph} 0x00>;
\t\t\tclock-names = "xo";
\t\t\tpower-domains = <{rpmhpd_ph} 0x00 {rpmhpd_ph} 0x08>;
\t\t\tpower-domain-names = "cx", "mx";
\t\t\tmemory-region = <{wpss_mem_ph}>;
\t\t\tqcom,qmp = <{aoss_qmp_ph}>;
\t\t\tqcom,smem-states = <{wpss_out_ph} 0x00>;
\t\t\tqcom,smem-state-names = "stop";
\t\t\tfirmware-name = "qca6750/wpss.mdt";
\t\t\tstatus = "okay";
\t\t\tphandle = <{wpss_ph}>;

\t\t\tglink-edge {{
\t\t\t\tinterrupts-extended = <{ipcc_ph} 0x18 0x00 0x01>;
\t\t\t\tmboxes = <{ipcc_ph} 0x18 0x00>;
\t\t\t\tlabel = "wpss";
\t\t\t\tqcom,remote-pid = <0x0d>;
\t\t\t}};
\t\t}};

\t\twifi@17110040 {{
\t\t\tcompatible = "qcom,wcn6750-wifi";
\t\t\treg = <0x17110040 0x00>;
\t\t\tiommus = <{smmu_ph} 0x1400 0x01>;
\t\t\tinterrupts = <{irqs}>;
\t\t\tqcom,rproc = <{wpss_ph}>;
\t\t\tqcom,smem-states = <{ph_wlan_smp2p_out} 0x00>;
\t\t\tqcom,smem-state-names = "wlan-smp2p-out";
\t\t\tdma-coherent;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ph_wifi}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tremoteproc-wpss@9bb00000 \{$', wpss_wifi_new)
    dts = dts.replace('"/soc/remoteproc-wpss@9bb00000"', '"/soc/remoteproc@8a00000"')
    return dts



def patch_gpu(dts: str) -> str:
    """Enable mainline gpucc, gxclkctl, adreno_smmu, GMU (810.0), and Adreno A810 GPU."""
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    rpmhpd_ph = get_phandle(dts, r'^\t\t\tpower-controller \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    aoss_qmp_ph = get_phandle(dts, r'^\t\tpower-controller@c300000 \{$')
    gpucc_ph = get_phandle(dts, r'^\t\tclock-controller@3d90000 \{$')
    ph_gxclkctl = get_phandle(dts, r'^\t\tsyscon@3d64000 \{$')
    adreno_smmu_ph = get_phandle(dts, r'^\t\tkgsl-smmu@3da0000 \{$')
    gpu_ph = get_phandle(dts, r'^\t\tqcom,kgsl-3d0@3d00000 \{$')
    gpu_ucode_ph = get_phandle(dts, r'^\t\tgpu_microcode_region@9ea9a000 \{$')
    ph_gmu, ph_gmu_opp, ph_gpu_opp = next_phandles(dts, 3)

    gxclkctl_new = f"""\t\tclock-controller@3d64000 {{
\t\t\tcompatible = "qcom,milos-gxclkctl";
\t\t\treg = <0x3d64000 0x6000>;
\t\t\tpower-domains = <{rpmhpd_ph} 0x03 {gpucc_ph} 0x00>;
\t\t\t#power-domain-cells = <0x01>;
\t\t\tphandle = <{ph_gxclkctl}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tsyscon@3d64000 \{$', gxclkctl_new)

    gpucc_new = f"""\t\tclock-controller@3d90000 {{
\t\t\tcompatible = "qcom,milos-gpucc";
\t\t\treg = <0x3d90000 0x9800>;
\t\t\tclocks = <{rpmhcc_ph} 0x00 {gcc_ph} 0x21 {gcc_ph} 0x22>;
\t\t\t#clock-cells = <0x01>;
\t\t\t#reset-cells = <0x01>;
\t\t\t#power-domain-cells = <0x01>;
\t\t\tphandle = <{gpucc_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tclock-controller@3d90000 \{$', gpucc_new)

    adreno_smmu_new = f"""\t\tiommu@3da0000 {{
\t\t\tcompatible = "qcom,milos-smmu-500", "qcom,adreno-smmu", "qcom,smmu-500", "arm,mmu-500";
\t\t\treg = <0x3da0000 0x40000>;
\t\t\t#iommu-cells = <0x02>;
\t\t\t#global-interrupts = <0x01>;
\t\t\tinterrupts = <0x00 0x2a1 0x04 0x00 0x2a5 0x04 0x00 0x2a6 0x04 0x00 0x2a7 0x04 0x00 0x2a8 0x04 0x00 0x2a9 0x04 0x00 0x2aa 0x04 0x00 0x2ab 0x04 0x00 0x2ac 0x04 0x00 0x2ad 0x04 0x00 0x2ae 0x04 0x00 0x2af 0x04 0x00 0x1a6 0x04 0x00 0x1dc 0x04 0x00 0x23e 0x04 0x00 0x23f 0x04 0x00 0x240 0x04 0x00 0x241 0x04 0x00 0x293 0x04 0x00 0x295 0x04 0x00 0x298 0x04 0x00 0x299 0x04 0x00 0x29a 0x04 0x00 0x29c 0x04 0x00 0x29d 0x04 0x00 0x2bb 0x04>;
\t\t\tclocks = <{gpucc_ph} 0x14 {gcc_ph} 0x23 {gcc_ph} 0x24 {gpucc_ph} 0x02>;
\t\t\tclock-names = "hlos", "bus", "iface", "ahb";
\t\t\tpower-domains = <{gpucc_ph} 0x00>;
\t\t\tdma-coherent;
\t\t\tphandle = <{adreno_smmu_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tkgsl-smmu@3da0000 \{$', adreno_smmu_new)

    for legacy_re in (
        r'^\t\tqcom,gdsc@3d99108 \{$',
        r'^\t\tqcom,gdsc@3d68024 \{$',
        r'^\t\tqcom,kgsl-iommu@3da0000 \{$',
        r'^\t\tqcom,gmu@3d37000 \{$',
    ):
        dts = replace_node_block(dts, legacy_re, "")

    gpu_opps = "\n".join([
        f"\t\t\t\topp-{hz} {{ opp-hz = /bits/ 64 <{hz}>; opp-level = <{lvl}>; opp-peak-kBps = <{bw}>; qcom,opp-acd-level = <{acd}>; }};"
        for hz, lvl, bw, acd in [
            (264000000, "0x38", 1000000, "0xc8295ffd"),
            (362000000, "0x40", 2136719, "0xc02c5ffd"),
            (510000000, "0x80", 6074219, "0x882b5ffd"),
            (644000000, "0xc0", 6605212, "0x882a5ffd"),
            (688000000, "0xe0", 8180054, "0x882a5ffd"),
            (763000000, "0x100", 10753036, "0xa8295ffd"),
            (895000000, "0x140", 12484375, "0x88295ffd"),
            (960000000, "0x180", 12484375, "0xa8285ffd"),
            (1050000000, "0x1a0", 18597657, "0x88285ffd"),
            (1150000000, "0x1b0", 18597657, "0xa02f5ffd"),
        ]
    ])

    gpu_and_gmu = f"""\t\tgmu@3d6c000 {{
\t\t\tcompatible = "qcom,adreno-gmu-810.0", "qcom,adreno-gmu";
\t\t\treg = <0x3d6c000 0x24000>;
\t\t\treg-names = "gmu";
\t\t\tinterrupts = <0x00 0x130 0x04 0x00 0x131 0x04>;
\t\t\tinterrupt-names = "hfi", "gmu";
\t\t\tclocks = <{gpucc_ph} 0x02 {gpucc_ph} 0x06 {gpucc_ph} 0x08 {gcc_ph} 0x14 {gcc_ph} 0x23 {gpucc_ph} 0x17>;
\t\t\tclock-names = "ahb", "gmu", "cxo", "axi", "memnoc", "hub";
\t\t\tpower-domains = <{gpucc_ph} 0x00 {ph_gxclkctl} 0x00>;
\t\t\tpower-domain-names = "cx", "gx";
\t\t\tiommus = <{adreno_smmu_ph} 0x05 0x00>;
\t\t\tqcom,qmp = <{aoss_qmp_ph}>;
\t\t\toperating-points-v2 = <{ph_gmu_opp}>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ph_gmu}>;

\t\t\topp-table {{
\t\t\t\tcompatible = "operating-points-v2";
\t\t\t\tphandle = <{ph_gmu_opp}>;

\t\t\t\topp-350000000 {{
\t\t\t\t\topp-hz = /bits/ 64 <350000000>;
\t\t\t\t\topp-level = <0x40>;
\t\t\t\t}};

\t\t\t\topp-650000000 {{
\t\t\t\t\topp-hz = /bits/ 64 <650000000>;
\t\t\t\t\topp-level = <0x80>;
\t\t\t\t}};
\t\t\t}};
\t\t}};

\t\tgpu@3d00000 {{
\t\t\tcompatible = "qcom,adreno-44010000", "qcom,adreno";
\t\t\treg = <0x3d00000 0x64000 0x3d9e000 0x2000>;
\t\t\treg-names = "kgsl_3d0_reg_memory", "cx_mem";
\t\t\tinterrupts = <0x00 0x12c 0x04>;
\t\t\tiommus = <{adreno_smmu_ph} 0x00 0x00>;
\t\t\toperating-points-v2 = <{ph_gpu_opp}>;
\t\t\tqcom,gmu = <{ph_gmu}>;
\t\t\t#cooling-cells = <0x02>;
\t\t\tinterconnects = <{gem_noc_ph} 0x03 0x00 {mc_virt_ph} 0x01 0x00>;
\t\t\tinterconnect-names = "gfx-mem";
\t\t\tstatus = "okay";
\t\t\tphandle = <{gpu_ph}>;

\t\t\topp-table {{
\t\t\t\tcompatible = "operating-points-v2-adreno", "operating-points-v2";
\t\t\t\tphandle = <{ph_gpu_opp}>;
{gpu_opps}
\t\t\t}};

\t\t\tzap-shader {{
\t\t\t\tmemory-region = <{gpu_ucode_ph}>;
\t\t\t\tfirmware-name = "qcom/gen80300_zap.mbn";
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,kgsl-3d0@3d00000 \{$', gpu_and_gmu)
    dts = dts.replace('"/soc/qcom,kgsl-3d0@3d00000"', '"/soc/gpu@3d00000"')
    return dts



def patch_reboot_reason(dts: str) -> str:
    nvmem_cell = get_direct_prop(dts, r'^\t\treboot_reason \{$', "nvmem-cells")
    rbm_new = f"""\t\treboot_reason {{
\t\t\tcompatible = "qcom,reboot-reason";
\t\t\tnvmem-cells = <{nvmem_cell}>;
\t\t\tnvmem-cell-names = "restart_reason";
\t\t\tmode-bootloader = <0x02>;
\t\t\tmode-recovery = <0x03>;
\t\t}};"""
    return replace_node_block(dts, r'^\t\treboot_reason \{$', rbm_new)


def patch_adsp(dts: str) -> str:
    """Enable mainline ADSP PAS remoteproc and GPR/Q6APM/Q6PRM children."""
    pdc_ph = get_phandle(dts, r'^\t\tinterrupt-controller@b220000 \{$')
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    rpmhpd_ph = get_phandle(dts, r'^\t\t\tpower-controller \{$')
    lpass_ag_noc_ph = get_phandle(dts, r'^\t\tinterconnect@3C40000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    aoss_qmp_ph = get_phandle(dts, r'^\t\tpower-controller@c300000 \{$')
    ipcc_ph = get_phandle(dts, r'^\t\tqcom,ipcc@405000 \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    adspslpi_mem_ph = get_phandle(dts, r'^\t\tadspslpi_region@99300000 \{$')
    adsp_dtb_mem_ph = get_phandle(dts, r'^\t\tq6_adsp_dtb_region@99280000 \{$')

    m_adsp_smp2p = re.search(r'^\t\tqcom,smp2p-adsp \{[\s\S]*?^\t\t\};', dts, re.M)
    if not m_adsp_smp2p:
        raise SystemExit("failed to find qcom,smp2p-adsp block")
    adsp_smp2p_blk = m_adsp_smp2p.group(0)
    adsp_out_ph = get_phandle(adsp_smp2p_blk, r'^\t\t\tmaster-kernel \{$')
    adsp_in_ph = get_phandle(adsp_smp2p_blk, r'^\t\t\tslave-kernel \{$')

    adsp_ph = get_phandle(dts, r'^\t\tremoteproc-adsp@03000000 \{$')
    gpr_ph = get_phandle(dts, r'^\t\t\t\tqcom,gpr \{$')
    q6prm_ph = get_phandle(dts, r'^\t\t\t\t\tq6prm \{$')
    ph_q6apm, ph_q6apmbedai, ph_q6apmdai, ph_q6prmcc = next_phandles(dts, 4)

    adsp_new = f"""\t\tremoteproc@3000000 {{
\t\t\tcompatible = "qcom,milos-adsp-pas";
\t\t\treg = <0x03000000 0x00010000>;
\t\t\tinterrupts-extended = <{pdc_ph} 0x06 0x01 {adsp_in_ph} 0x00 0x01 {adsp_in_ph} 0x01 0x01 {adsp_in_ph} 0x02 0x01 {adsp_in_ph} 0x03 0x01 {adsp_in_ph} 0x07 0x01>;
\t\t\tinterrupt-names = "wdog", "fatal", "ready", "handover", "stop-ack", "shutdown-ack";
\t\t\tclocks = <{rpmhcc_ph} 0x00>;
\t\t\tclock-names = "xo";
\t\t\tpower-domains = <{rpmhpd_ph} 0x04 {rpmhpd_ph} 0x05>;
\t\t\tpower-domain-names = "lcx", "lmx";
\t\t\tinterconnects = <{lpass_ag_noc_ph} 0x00 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\tmemory-region = <{adspslpi_mem_ph} {adsp_dtb_mem_ph}>;
\t\t\tqcom,qmp = <{aoss_qmp_ph}>;
\t\t\tqcom,smem-states = <{adsp_out_ph} 0x00>;
\t\t\tqcom,smem-state-names = "stop";
\t\t\tfirmware-name = "adsp.mdt", "adsp_dtb.mdt";
\t\t\tstatus = "okay";
\t\t\tphandle = <{adsp_ph}>;

\t\t\tglink-edge {{
\t\t\t\tinterrupts-extended = <{ipcc_ph} 0x03 0x00 0x01>;
\t\t\t\tmboxes = <{ipcc_ph} 0x03 0x00>;
\t\t\t\tlabel = "lpass";
\t\t\t\tqcom,remote-pid = <0x02>;

\t\t\t\tgpr {{
\t\t\t\t\tcompatible = "qcom,gpr";
\t\t\t\t\tqcom,glink-channels = "adsp_apps";
\t\t\t\t\tqcom,domain = <0x02>;
\t\t\t\t\tqcom,intents = <0x200 0x14>;
\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t#size-cells = <0x00>;
\t\t\t\t\tphandle = <{gpr_ph}>;

\t\t\t\t\tservice@1 {{
\t\t\t\t\t\tcompatible = "qcom,q6apm";
\t\t\t\t\t\treg = <0x01>;
\t\t\t\t\t\t#sound-dai-cells = <0x00>;
\t\t\t\t\t\tqcom,protection-domain = "avs/audio", "msm/adsp/audio_pd";
\t\t\t\t\t\tphandle = <{ph_q6apm}>;

\t\t\t\t\t\tbedais {{
\t\t\t\t\t\t\tcompatible = "qcom,q6apm-lpass-dais";
\t\t\t\t\t\t\t#sound-dai-cells = <0x01>;
\t\t\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t\t\t#size-cells = <0x00>;
\t\t\t\t\t\t\tphandle = <{ph_q6apmbedai}>;

\t\t\t\t\t\t\tdai@10 {{
\t\t\t\t\t\t\t\treg = <0x10>;
\t\t\t\t\t\t\t\tclocks = <{ph_q6prmcc} 0x01 0x01>;
\t\t\t\t\t\t\t\tclock-names = "bclk";
\t\t\t\t\t\t\t}};
\t\t\t\t\t\t}};

\t\t\t\t\t\tdais {{
\t\t\t\t\t\t\tcompatible = "qcom,q6apm-dais";
\t\t\t\t\t\t\tiommus = <{smmu_ph} 0x1001 0x00 {smmu_ph} 0x1061 0x00>;
\t\t\t\t\t\t\tphandle = <{ph_q6apmdai}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};

\t\t\t\t\tservice@2 {{
\t\t\t\t\t\tcompatible = "qcom,q6prm";
\t\t\t\t\t\treg = <0x02>;
\t\t\t\t\t\tqcom,protection-domain = "avs/audio", "msm/adsp/audio_pd";
\t\t\t\t\t\tphandle = <{q6prm_ph}>;

\t\t\t\t\t\tclock-controller {{
\t\t\t\t\t\t\tcompatible = "qcom,q6prm-lpass-clocks";
\t\t\t\t\t\t\t#clock-cells = <0x02>;
\t\t\t\t\t\t\tphandle = <{ph_q6prmcc}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tfastrpc {{
\t\t\t\t\tcompatible = "qcom,fastrpc";
\t\t\t\t\tqcom,glink-channels = "fastrpcglink-apps-dsp";
\t\t\t\t\tlabel = "adsp";
\t\t\t\t\tqcom,non-secure-domain;
\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t#size-cells = <0x00>;

\t\t\t\t\tcompute-cb@3 {{
\t\t\t\t\t\tcompatible = "qcom,fastrpc-compute-cb";
\t\t\t\t\t\treg = <0x03>;
\t\t\t\t\t\tiommus = <{smmu_ph} 0x1003 0x00 {smmu_ph} 0x1063 0x00>;
\t\t\t\t\t\tdma-coherent;
\t\t\t\t\t}};

\t\t\t\t\tcompute-cb@4 {{
\t\t\t\t\t\tcompatible = "qcom,fastrpc-compute-cb";
\t\t\t\t\t\treg = <0x04>;
\t\t\t\t\t\tiommus = <{smmu_ph} 0x1004 0x00 {smmu_ph} 0x1064 0x00>;
\t\t\t\t\t\tdma-coherent;
\t\t\t\t\t}};

\t\t\t\t\tcompute-cb@5 {{
\t\t\t\t\t\tcompatible = "qcom,fastrpc-compute-cb";
\t\t\t\t\t\treg = <0x05>;
\t\t\t\t\t\tiommus = <{smmu_ph} 0x1005 0x00 {smmu_ph} 0x1065 0x00>;
\t\t\t\t\t\tdma-coherent;
\t\t\t\t\t}};

\t\t\t\t\tcompute-cb@6 {{
\t\t\t\t\t\tcompatible = "qcom,fastrpc-compute-cb";
\t\t\t\t\t\treg = <0x06>;
\t\t\t\t\t\tiommus = <{smmu_ph} 0x1006 0x00 {smmu_ph} 0x1066 0x00>;
\t\t\t\t\t\tdma-coherent;
\t\t\t\t\t}};

\t\t\t\t\tcompute-cb@7 {{
\t\t\t\t\t\tcompatible = "qcom,fastrpc-compute-cb";
\t\t\t\t\t\treg = <0x07>;
\t\t\t\t\t\tiommus = <{smmu_ph} 0x1007 0x00 {smmu_ph} 0x1067 0x00>;
\t\t\t\t\t\tdma-coherent;
\t\t\t\t\t}};
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tremoteproc-adsp@03000000 \{$', adsp_new)
    dts = dts.replace('"/soc/remoteproc-adsp@03000000/glink-edge/qcom,gpr/q6prm"', '"/soc/remoteproc@3000000/glink-edge/gpr/service@2"')
    dts = dts.replace('"/soc/remoteproc-adsp@03000000/glink-edge/qcom,gpr"', '"/soc/remoteproc@3000000/glink-edge/gpr"')
    dts = dts.replace('"/soc/remoteproc-adsp@03000000/glink-edge"', '"/soc/remoteproc@3000000/glink-edge"')
    dts = dts.replace('"/soc/remoteproc-adsp@03000000"', '"/soc/remoteproc@3000000"')
    return dts



def patch_touch(dts: str) -> str:
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    clk_virt_ph = get_phandle(dts, r'^\t\tinterconnect@0 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    aggre2_noc_ph = get_phandle(dts, r'^\t\tinterconnect@1700000 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    l11b_ph = get_phandle(dts, r'^\t\t\t\tldo11 \{$')
    l22b_ph = get_phandle(dts, r'^\t\t\t\tldo22 \{$')
    gpi0_ph = get_phandle(dts, r'^\t\tqcom,gpi-dma@a00000 \{$')
    gpi0_irqs = get_direct_prop(dts, r'^\t\tqcom,gpi-dma@a00000 \{$', "interrupts")
    qup0_ph = get_phandle(dts, r'^\t\tqcom,qupv3_0_geni_se@ac0000 \{$')

    ph_spi0_dc, ph_spi0_cs, ph_ts_act = next_phandles(dts, 3)

    # Insert after sde-te-suspend-state inside pinctrl@f100000
    anchor_re = r'(\t\t\tsde-te-suspend-state \{\n[\s\S]*?\t\t\t\};)'
    pinctrl_extra = f"""\\1

\t\t\tqup-spi0-data-clk-state {{
\t\t\t\tpins = "gpio0", "gpio1", "gpio2";
\t\t\t\tfunction = "qup0_se0";
\t\t\t\tdrive-strength = <0x06>;
\t\t\t\tbias-disable;
\t\t\t\tphandle = <{ph_spi0_dc}>;
\t\t\t}};

\t\t\tqup-spi0-cs-state {{
\t\t\t\tpins = "gpio3";
\t\t\t\tfunction = "qup0_se0";
\t\t\t\tdrive-strength = <0x06>;
\t\t\t\tbias-disable;
\t\t\t\tphandle = <{ph_spi0_cs}>;
\t\t\t}};

\t\t\tts-active-state {{
\t\t\t\tpins = "gpio19", "gpio20";
\t\t\t\tfunction = "gpio";
\t\t\t\tdrive-strength = <0x08>;
\t\t\t\tbias-pull-up;
\t\t\t\tphandle = <{ph_ts_act}>;
\t\t\t}};"""
    dts, n = re.subn(anchor_re, pinctrl_extra, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert SPI0/touch pinctrl states under pinctrl@f100000")

    gpi_new = f"""\t\tdma-controller@a00000 {{
\t\t\tcompatible = "qcom,milos-gpi-dma", "qcom,sm6350-gpi-dma";
\t\t\treg = <0x00a00000 0x00060000>;
\t\t\tinterrupts = <{gpi0_irqs}>;
\t\t\tdma-channels = <0x0c>;
\t\t\tdma-channel-mask = <0x3e>;
\t\t\t#dma-cells = <0x03>;
\t\t\tiommus = <{smmu_ph} 0x576 0x00>;
\t\t\tdma-coherent;
\t\t\tstatus = "okay";
\t\t\tphandle = <{gpi0_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,gpi-dma@a00000 \{$', gpi_new)

    qup0_new = f"""\t\tgeniqup@ac0000 {{
\t\t\tcompatible = "qcom,geni-se-qup";
\t\t\treg = <0x00ac0000 0x00002000>;
\t\t\tclocks = <{gcc_ph} 0x70 {gcc_ph} 0x71>;
\t\t\tclock-names = "m-ahb", "s-ahb";
\t\t\tinterconnects = <{clk_virt_ph} 0x00 0x07 {clk_virt_ph} 0x02 0x07>;
\t\t\tinterconnect-names = "qup-core";
\t\t\tiommus = <{smmu_ph} 0x563 0x00>;
\t\t\tdma-coherent;
\t\t\t#address-cells = <0x01>;
\t\t\t#size-cells = <0x01>;
\t\t\tranges;
\t\t\tstatus = "okay";
\t\t\tphandle = <{qup0_ph}>;

\t\t\tspi@a80000 {{
\t\t\t\tcompatible = "qcom,geni-spi";
\t\t\t\treg = <0x00a80000 0x00004000>;
\t\t\t\tinterrupts = <0x00 0x208 0x04>;
\t\t\t\tclocks = <{gcc_ph} 0x50>;
\t\t\t\tclock-names = "se";
\t\t\t\tinterconnects = <{clk_virt_ph} 0x00 0x07 {clk_virt_ph} 0x02 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x11 0x03 {aggre2_noc_ph} 0x02 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\t\tinterconnect-names = "qup-core", "qup-config", "qup-memory";
\t\t\t\tdmas = <{gpi0_ph} 0x00 0x00 0x01 {gpi0_ph} 0x01 0x00 0x01>;
\t\t\t\tdma-names = "tx", "rx";
\t\t\t\tpinctrl-0 = <{ph_spi0_dc} {ph_spi0_cs}>;
\t\t\t\tpinctrl-names = "default";
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;
\t\t\t\tstatus = "okay";

\t\t\t\ttouchscreen@0 {{
\t\t\t\t\tcompatible = "focaltech,fts_ts";
\t\t\t\t\treg = <0x00>;
\t\t\t\t\tspi-max-frequency = <0xb71b00>;
\t\t\t\t\tinterrupt-parent = <{tlmm_ph}>;
\t\t\t\t\tinterrupts = <0x13 0x02>;
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x14 0x01>;
\t\t\t\t\tpinctrl-0 = <{ph_ts_act}>;
\t\t\t\t\tpinctrl-names = "default";
\t\t\t\t\tvci-supply = <{l22b_ph}>;
\t\t\t\t\tvddio-supply = <{l11b_ph}>;
\t\t\t\t\ttouchscreen-size-x = <0x438>;
\t\t\t\t\ttouchscreen-size-y = <0x958>;
\t\t\t\t\ttouchscreen-x-mm = <0x47>;
\t\t\t\t\ttouchscreen-y-mm = <0x9d>;
\t\t\t\t\tfocaltech,max-touch-number = <0x0a>;
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,qupv3_0_geni_se@ac0000 \{$', qup0_new)
    dts = dts.replace('"/soc/qcom,qupv3_0_geni_se@ac0000/spi@a80000"', '"/soc/geniqup@ac0000/spi@a80000"')
    dts = dts.replace('"/soc/qcom,qupv3_0_geni_se@ac0000"', '"/soc/geniqup@ac0000"')
    return dts



def patch_audio_i2c(dts: str) -> str:
    """Enable gpi_dma1, i2c@898000 (TFA9873 L/R), i2s0 pinctrl, and root sound card."""
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    clk_virt_ph = get_phandle(dts, r'^\t\tinterconnect@0 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    aggre1_noc_ph = get_phandle(dts, r'^\t\tinterconnect@16E0000 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    gpi1_ph = get_phandle(dts, r'^\t\tqcom,gpi-dma@800000 \{$')
    gpi1_irqs = get_direct_prop(dts, r'^\t\tqcom,gpi-dma@800000 \{$', "interrupts")
    qup1_ph = get_phandle(dts, r'^\t\tqcom,qupv3_1_geni_se@8c0000 \{$')
    i2c13_ph = get_phandle(dts, r'^\t\t\ti2c@898000 \{$')
    q6apm_ph = get_phandle(dts, r'^\t\t\t\t\tservice@1 \{$')
    q6apmbedai_ph = get_phandle(dts, r'^\t\t\t\t\t\tbedais \{$')
    ph_i2c13_dc, ph_i2s0_act, ph_tfa_l, ph_tfa_r = next_phandles(dts, 4)

    anchor_re = r'(\t\t\tts-active-state \{\n[\s\S]*?\t\t\t\};)'
    pinctrl_extra = f"""\\1

\t\t\tqup-i2c13-data-clk-state {{
\t\t\t\tpins = "gpio59", "gpio60";
\t\t\t\tfunction = "qup1_se6";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-up;
\t\t\t\tphandle = <{ph_i2c13_dc}>;
\t\t\t}};

\t\t\ti2s0-active-state {{
\t\t\t\tphandle = <{ph_i2s0_act}>;

\t\t\t\tsck-pins {{
\t\t\t\t\tpins = "gpio15";
\t\t\t\t\tfunction = "i2s0_sck";
\t\t\t\t\tdrive-strength = <0x08>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};

\t\t\t\tdata0-pins {{
\t\t\t\t\tpins = "gpio16";
\t\t\t\t\tfunction = "i2s0_data0";
\t\t\t\t\tdrive-strength = <0x08>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};

\t\t\t\tdata1-pins {{
\t\t\t\t\tpins = "gpio17";
\t\t\t\t\tfunction = "i2s0_data1";
\t\t\t\t\tdrive-strength = <0x08>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};

\t\t\t\tws-pins {{
\t\t\t\t\tpins = "gpio18";
\t\t\t\t\tfunction = "i2s0_ws";
\t\t\t\t\tdrive-strength = <0x08>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};
\t\t\t}};"""
    dts, n = re.subn(anchor_re, pinctrl_extra, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert i2c13/i2s0 pinctrl states under pinctrl@f100000")

    gpi1_new = f"""\t\tdma-controller@800000 {{
\t\t\tcompatible = "qcom,milos-gpi-dma", "qcom,sm6350-gpi-dma";
\t\t\treg = <0x00800000 0x00060000>;
\t\t\tinterrupts = <{gpi1_irqs}>;
\t\t\tdma-channels = <0x0c>;
\t\t\tdma-channel-mask = <0x3f>;
\t\t\t#dma-cells = <0x03>;
\t\t\tiommus = <{smmu_ph} 0x36 0x00>;
\t\t\tdma-coherent;
\t\t\tstatus = "okay";
\t\t\tphandle = <{gpi1_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,gpi-dma@800000 \{$', gpi1_new)

    qup1_new = f"""\t\tgeniqup@8c0000 {{
\t\t\tcompatible = "qcom,geni-se-qup";
\t\t\treg = <0x008c0000 0x00002000>;
\t\t\tclocks = <{gcc_ph} 0x72 {gcc_ph} 0x73>;
\t\t\tclock-names = "m-ahb", "s-ahb";
\t\t\tinterconnects = <{clk_virt_ph} 0x01 0x07 {clk_virt_ph} 0x03 0x07>;
\t\t\tinterconnect-names = "qup-core";
\t\t\tiommus = <{smmu_ph} 0x23 0x00>;
\t\t\tdma-coherent;
\t\t\t#address-cells = <0x01>;
\t\t\t#size-cells = <0x01>;
\t\t\tranges;
\t\t\tstatus = "okay";
\t\t\tphandle = <{qup1_ph}>;

\t\t\ti2c@898000 {{
\t\t\t\tcompatible = "qcom,geni-i2c";
\t\t\t\treg = <0x00898000 0x00004000>;
\t\t\t\tinterrupts = <0x00 0x1cd 0x04>;
\t\t\t\tclocks = <{gcc_ph} 0x6e>;
\t\t\t\tclock-names = "se";
\t\t\t\tinterconnects = <{clk_virt_ph} 0x01 0x07 {clk_virt_ph} 0x03 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x12 0x03 {aggre1_noc_ph} 0x00 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\t\tinterconnect-names = "qup-core", "qup-config", "qup-memory";
\t\t\t\tdmas = <{gpi1_ph} 0x00 0x06 0x03 {gpi1_ph} 0x01 0x06 0x03>;
\t\t\t\tdma-names = "tx", "rx";
\t\t\t\tpinctrl-0 = <{ph_i2c13_dc}>;
\t\t\t\tpinctrl-names = "default";
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;
\t\t\t\tstatus = "okay";
\t\t\t\tphandle = <{i2c13_ph}>;

\t\t\t\tamplifier@34 {{
\t\t\t\t\tcompatible = "nxp,tfa9873";
\t\t\t\t\treg = <0x34>;
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x8d 0x00>;
\t\t\t\t\tsound-name-prefix = "Left";
\t\t\t\t\t#sound-dai-cells = <0x00>;
\t\t\t\t\tphandle = <{ph_tfa_l}>;
\t\t\t\t}};

\t\t\t\tamplifier@35 {{
\t\t\t\t\tcompatible = "nxp,tfa9873";
\t\t\t\t\treg = <0x35>;
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x8e 0x00>;
\t\t\t\t\tsound-name-prefix = "Right";
\t\t\t\t\t#sound-dai-cells = <0x00>;
\t\t\t\t\tphandle = <{ph_tfa_r}>;
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,qupv3_1_geni_se@8c0000 \{$', qup1_new)
    dts = dts.replace('"/soc/qcom,qupv3_1_geni_se@8c0000/i2c@898000"', '"/soc/geniqup@8c0000/i2c@898000"')
    dts = dts.replace('"/soc/qcom,qupv3_1_geni_se@8c0000"', '"/soc/geniqup@8c0000"')

    sound_node = f"""\tsound {{
\t\tcompatible = "nothing,asteroids-pro-sndcard";
\t\tmodel = "nothing-asteroids-pro";
\t\tpinctrl-0 = <{ph_i2s0_act}>;
\t\tpinctrl-names = "default";

\t\tpri-mi2s-playback-dai-link {{
\t\t\tlink-name = "Primary MI2S Playback";

\t\t\tcpu {{
\t\t\t\tsound-dai = <{q6apmbedai_ph} 0x10>;
\t\t\t}};

\t\t\tplatform {{
\t\t\t\tsound-dai = <{q6apm_ph}>;
\t\t\t}};

\t\t\tcodec {{
\t\t\t\tsound-dai = <{ph_tfa_l} {ph_tfa_r}>;
\t\t\t}};
\t\t}};
\t}};
}};"""
    dts, n = re.subn(r'\n\};\s*\Z', '\n\n' + sound_node + '\n', dts, count=1)
    if n != 1:
        raise SystemExit("failed to insert root sound node")
    return dts


def patch_pmic_glink(dts: str) -> str:
    """Disable stock Android pmic_glink nodes and add mainline /pmic-glink for qcom-battmgr (#20)."""
    for pat in (r'^\t\tqcom,pmic_glink \{$', r'^\t\tqcom,pmic_glink_log \{$'):
        m = re.search(pat, dts, flags=re.M)
        if m:
            pos = dts.find("{", m.start()) + 1
            dts = dts[:pos] + '\n\t\t\tstatus = "disabled";' + dts[pos:]

    pmic_glink_node = """\tpmic-glink {
\t\tcompatible = "qcom,milos-pmic-glink", "qcom,sm8550-pmic-glink", "qcom,pmic-glink";
\t\t#address-cells = <0x01>;
\t\t#size-cells = <0x00>;
\t\tstatus = "okay";

\t\tconnector@0 {
\t\t\tcompatible = "usb-c-connector";
\t\t\treg = <0x00>;
\t\t\tpower-role = "dual";
\t\t\tdata-role = "dual";
\t\t};
\t};
};"""
    dts, n = re.subn(r'\n\};\s*\Z', '\n\n' + pmic_glink_node + '\n', dts, count=1)
    if n != 1:
        raise SystemExit("failed to insert root pmic-glink node")
    return dts


def patch_bluetooth(dts: str) -> str:
    """Enable uart11 (serial@890000) and WCN6750 Bluetooth serdev for hci_qca (#18)."""
    m_bt = re.search(r'^\t\tbt_wcn6750 \{$', dts, flags=re.M)
    if m_bt:
        pos = dts.find("{", m_bt.start()) + 1
        dts = dts[:pos] + '\n\t\t\tstatus = "disabled";' + dts[pos:]

    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    clk_virt_ph = get_phandle(dts, r'^\t\tinterconnect@0 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    s1b_ph = get_phandle(dts, r'^\t\t\t\tsmps1 \{$')
    s2b_ph = get_phandle(dts, r'^\t\t\t\tsmps2 \{$')
    s3b_ph = get_phandle(dts, r'^\t\t\t\tsmps3 \{$')
    l7b_ph = get_phandle(dts, r'^\t\t\t\tldo7 \{$')
    pm3001a_ph = get_phandle(dts, r'^\t\tpm3001a-s1j \{$')
    ph_u11_def, ph_u11_cr, ph_bt_en, ph_bt_sw = next_phandles(dts, 4)

    anchor_re = r'(\t\t\tts-active-state \{\n[\s\S]*?\t\t\t\};)'
    bt_pins = f"""\\1

\t\t\tqup-uart11-cts-rts-state {{
\t\t\t\tpins = "gpio48", "gpio49";
\t\t\t\tfunction = "qup1_se4";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-down;
\t\t\t\tphandle = <{ph_u11_cr}>;
\t\t\t}};

\t\t\tqup-uart11-default-state {{
\t\t\t\tpins = "gpio50", "gpio51";
\t\t\t\tfunction = "qup1_se4";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-up;
\t\t\t\tphandle = <{ph_u11_def}>;
\t\t\t}};

\t\t\tbt-enable-default-state {{
\t\t\t\tpins = "gpio53";
\t\t\t\tfunction = "gpio";
\t\t\t\toutput-low;
\t\t\t\tbias-disable;
\t\t\t\tphandle = <{ph_bt_en}>;
\t\t\t}};

\t\t\tbt-sw-ctrl-state {{
\t\t\t\tpins = "gpio45";
\t\t\t\tfunction = "gpio";
\t\t\t\tbias-pull-down;
\t\t\t\tphandle = <{ph_bt_sw}>;
\t\t\t}};"""
    dts, n = re.subn(anchor_re, bt_pins, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert BT/uart11 pinctrl states under pinctrl@f100000")

    uart11_node = f"""\t\t\tserial@890000 {{
\t\t\t\tcompatible = "qcom,geni-uart";
\t\t\t\treg = <0x00890000 0x00004000>;
\t\t\t\tinterrupts = <0x00 0x24a 0x04>;
\t\t\t\tclocks = <{gcc_ph} 0x6a>;
\t\t\t\tclock-names = "se";
\t\t\t\tinterconnects = <{clk_virt_ph} 0x01 0x07 {clk_virt_ph} 0x03 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x12 0x03>;
\t\t\t\tinterconnect-names = "qup-core", "qup-config";
\t\t\t\tpinctrl-0 = <{ph_u11_def} {ph_u11_cr}>;
\t\t\t\tpinctrl-names = "default";
\t\t\t\tstatus = "okay";

\t\t\t\tbluetooth {{
\t\t\t\t\tcompatible = "qcom,wcn6750-bt";
\t\t\t\t\tpinctrl-0 = <{ph_bt_en} {ph_bt_sw}>;
\t\t\t\t\tpinctrl-names = "default";
\t\t\t\t\tenable-gpios = <{tlmm_ph} 0x35 0x00>;
\t\t\t\t\tswctrl-gpios = <{tlmm_ph} 0x2d 0x00>;
\t\t\t\t\tvddio-supply = <{l7b_ph}>;
\t\t\t\t\tvddaon-supply = <{s3b_ph}>;
\t\t\t\t\tvddbtcxmx-supply = <{s3b_ph}>;
\t\t\t\t\tvddrfacmn-supply = <{s3b_ph}>;
\t\t\t\t\tvddrfa0p8-supply = <{s3b_ph}>;
\t\t\t\t\tvddrfa1p7-supply = <{s1b_ph}>;
\t\t\t\t\tvddrfa1p2-supply = <{s2b_ph}>;
\t\t\t\t\tvddrfa2p2-supply = <{pm3001a_ph}>;
\t\t\t\t\tmax-speed = <0x30d400>;
\t\t\t\t}};
\t\t\t}};

"""
    dts, n = re.subn(r'(\t\tgeniqup@8c0000 \{[\s\S]*?)(\t\t\ti2c@898000 \{)', r'\1' + uart11_node + r'\2', dts, count=1)
    if n != 1:
        raise SystemExit("failed to insert serial@890000 inside geniqup@8c0000")
    dts = dts.replace('"/soc/qcom,qupv3_1_geni_se@8c0000/qcom,qup_uart@890000"', '"/soc/geniqup@8c0000/serial@890000"')
    return dts


def patch_camera(dts: str) -> str:
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    camcc_ph = get_phandle(dts, r'^\t\tclock-controller@adb0000 \{$')
    cci0_ph = get_phandle(dts, r'^\t\tqcom,cci0@ac15000 \{$')
    cci1_ph = get_phandle(dts, r'^\t\tqcom,cci1@ac16000 \{$')
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    pmr735b_s, pmr735b_e = find_node_block(dts, r'^\t\t\tqcom,pmr735b@5 \{$')
    pmr735b_gpio_ph = get_phandle(dts[pmr735b_s:pmr735b_e], r'^\t\t\t\tpinctrl@8800 \{$')
    gpi1_ph = get_phandle(dts, r'^\t\tdma-controller@800000 \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    clk_virt_ph = get_phandle(dts, r'^\t\tinterconnect@0 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    aggre1_noc_ph = get_phandle(dts, r'^\t\tinterconnect@16E0000 \{$')
    mmss_noc_ph = get_phandle(dts, r'^\t\tinterconnect@1400000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')

    s2b_ph = get_reg_phandle(dts, "vreg_s2b")
    bob_ph = get_reg_phandle(dts, "vreg_bob")
    l2b_ph = get_reg_phandle(dts, "vreg_l2b")
    l4b_ph = get_reg_phandle(dts, "vreg_l4b")

    gcc_clocks = get_direct_prop(dts, r'^\t\tclock-controller@100000 \{$', "clocks").split()
    sleep_clk = gcc_clocks[2]

    (
        ph_i2c7_pins,
        ph_cci0_0_act,
        ph_cci0_0_slp,
        ph_cci0_1_act,
        ph_cci0_1_slp,
        ph_cci1_0_act,
        ph_cci1_0_slp,
        ph_cci1_1_act,
        ph_cci1_1_slp,
        ph_mclk0_pins,
        ph_mclk1_pins,
        ph_mclk2_pins,
        ph_mclk3_pins,
        ph_wl_ldo1,
        ph_wl_ldo2,
        ph_wl_ldo3,
        ph_wl_ldo4,
        ph_wl_ldo5,
        ph_wl_ldo6,
        ph_wl_ldo7,
        ph_wl_ldo1_j,
        ph_wl_ldo2_j,
        ph_wl_ldo3_j,
        ph_wl_ldo4_j,
        ph_wl_ldo5_j,
        ph_gnj_ep,
        ph_front_ep,
        ph_imx882_ep,
        ph_imx355_ep,
        ph_csiphy0_ep,
        ph_csiphy1_ep,
        ph_csiphy2_ep,
        ph_csiphy3_ep,
        ph_vcm_wide,
        ph_vcm_tele,
    ) = next_phandles(dts, 35)

    cam_pins = f"""\t\t\tqup-i2c7-default-state {{
\t\t\t\tphandle = <{ph_i2c7_pins}>;

\t\t\t\tmux {{
\t\t\t\t\tpins = "gpio32", "gpio33";
\t\t\t\t\tfunction = "qup1_se0";
\t\t\t\t}};

\t\t\t\tconfig {{
\t\t\t\t\tpins = "gpio32", "gpio33";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci0-0-default-state {{
\t\t\t\tphandle = <{ph_cci0_0_act}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio88";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio89";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci0-0-sleep-state {{
\t\t\t\tphandle = <{ph_cci0_0_slp}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio88";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio89";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci0-1-default-state {{
\t\t\t\tphandle = <{ph_cci0_1_act}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio90";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio91";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci0-1-sleep-state {{
\t\t\t\tphandle = <{ph_cci0_1_slp}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio90";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio91";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci1-0-default-state {{
\t\t\t\tphandle = <{ph_cci1_0_act}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio92";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio93";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci1-0-sleep-state {{
\t\t\t\tphandle = <{ph_cci1_0_slp}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio92";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio93";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci1-1-default-state {{
\t\t\t\tphandle = <{ph_cci1_1_act}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio94";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio95";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-up = <0x898>;
\t\t\t\t}};
\t\t\t}};

\t\t\tcci1-1-sleep-state {{
\t\t\t\tphandle = <{ph_cci1_1_slp}>;

\t\t\t\tsda-pins {{
\t\t\t\t\tpins = "gpio94";
\t\t\t\t\tfunction = "cci_i2c_sda";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};

\t\t\t\tscl-pins {{
\t\t\t\t\tpins = "gpio95";
\t\t\t\t\tfunction = "cci_i2c_scl";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-pull-down;
\t\t\t\t}};
\t\t\t}};

\t\t\tcam-mclk0-default-state {{
\t\t\t\tphandle = <{ph_mclk0_pins}>;

\t\t\t\tmux {{
\t\t\t\t\tpins = "gpio83";
\t\t\t\t\tfunction = "cam_mclk";
\t\t\t\t}};

\t\t\t\tconfig {{
\t\t\t\t\tpins = "gpio83";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};
\t\t\t}};

\t\t\tcam-mclk1-default-state {{
\t\t\t\tphandle = <{ph_mclk1_pins}>;

\t\t\t\tmux {{
\t\t\t\t\tpins = "gpio84";
\t\t\t\t\tfunction = "cam_mclk";
\t\t\t\t}};

\t\t\t\tconfig {{
\t\t\t\t\tpins = "gpio84";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};
\t\t\t}};

\t\t\tcam-mclk2-default-state {{
\t\t\t\tphandle = <{ph_mclk2_pins}>;

\t\t\t\tmux {{
\t\t\t\t\tpins = "gpio85";
\t\t\t\t\tfunction = "cam_mclk";
\t\t\t\t}};

\t\t\t\tconfig {{
\t\t\t\t\tpins = "gpio85";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};
\t\t\t}};

\t\t\tcam-mclk3-default-state {{
\t\t\t\tphandle = <{ph_mclk3_pins}>;

\t\t\t\tmux {{
\t\t\t\t\tpins = "gpio86";
\t\t\t\t\tfunction = "cam_mclk";
\t\t\t\t}};

\t\t\t\tconfig {{
\t\t\t\t\tpins = "gpio86";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};
\t\t\t}};
"""
    dts, n = re.subn(r'(\t\tpinctrl@f100000 \{[\s\S]*?)(\t\t\tqup-uart11-cts-rts-state \{)', r'\1' + cam_pins + r'\2', dts, count=1)
    if n != 1:
        raise SystemExit("failed to add camera pinctrls inside pinctrl@f100000")

    dts = replace_node_block(dts, r'^\t\tqcom,gdsc@add5004 \{$', "")

    camcc_new = f"""\t\tclock-controller@adb0000 {{
\t\t\tcompatible = "qcom,milos-camcc";
\t\t\treg = <0x0adb0000 0x00040000>;
\t\t\tclocks = <{rpmhcc_ph} 0x00 {sleep_clk} {gcc_ph} 0x0c>;
\t\t\tinterconnects = <{mmss_noc_ph} 0x00 0x07 {mmss_noc_ph} 0x07 0x07>;
\t\t\t#clock-cells = <0x01>;
\t\t\t#reset-cells = <0x01>;
\t\t\t#power-domain-cells = <0x01>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{camcc_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tclock-controller@adb0000 \{$', camcc_new)

    i2c7_node = f"""\t\t\ti2c@880000 {{
\t\t\t\tcompatible = "qcom,geni-i2c";
\t\t\t\treg = <0x00880000 0x00004000>;
\t\t\t\tinterrupts = <0x00 0x175 0x04>;
\t\t\t\tclocks = <{gcc_ph} 0x62>;
\t\t\t\tclock-names = "se";
\t\t\t\tinterconnects = <{clk_virt_ph} 0x01 0x07 {clk_virt_ph} 0x03 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x12 0x03 {aggre1_noc_ph} 0x00 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\t\tinterconnect-names = "qup-core", "qup-config", "qup-memory";
\t\t\t\tdmas = <{gpi1_ph} 0x00 0x00 0x03 {gpi1_ph} 0x01 0x00 0x03>;
\t\t\t\tdma-names = "tx", "rx";
\t\t\t\tpinctrl-0 = <{ph_i2c7_pins}>;
\t\t\t\tpinctrl-names = "default";
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;
\t\t\t\tstatus = "okay";

\t\t\t\twl28681@35 {{
\t\t\t\t\tcompatible = "willsemi,wl28681";
\t\t\t\t\treg = <0x35>;
\t\t\t\t\treset-gpios = <{pmr735b_gpio_ph} 0x03 0x01>;
\t\t\t\t\tvin12-supply = <{s2b_ph}>;
\t\t\t\t\tvin34-supply = <{bob_ph}>;
\t\t\t\t\tvin5-supply = <{bob_ph}>;
\t\t\t\t\tvin6-supply = <{bob_ph}>;
\t\t\t\t\tvin7-supply = <{bob_ph}>;

\t\t\t\t\tregulators {{

\t\t\t\t\t\tWL_LDO1 {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO1";
\t\t\t\t\t\t\tregulator-min-microvolt = <0xffdc0>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0xffdc0>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo1}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO2 {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO2";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x101d00>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x101d00>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo2}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO3 {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO3";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x21a160>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x21a160>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo3}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO4 {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO4";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x1b86e0>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x1b86e0>;
\t\t\t\t\t\t\tregulator-always-on;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo4}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO5 {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO5";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x2f4d60>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2f4d60>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo5}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO6 {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO6";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x2dd660>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2dd660>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo6}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO7 {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO7";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x2ac920>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2ac920>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo7}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\twl28681@61 {{
\t\t\t\t\tcompatible = "willsemi,wl28681";
\t\t\t\t\treg = <0x61>;
\t\t\t\t\treset-gpios = <{pmr735b_gpio_ph} 0x04 0x01>;
\t\t\t\t\tvin12-supply = <{s2b_ph}>;
\t\t\t\t\tvin34-supply = <{bob_ph}>;
\t\t\t\t\tvin5-supply = <{bob_ph}>;
\t\t\t\t\tvin6-supply = <{bob_ph}>;
\t\t\t\t\tvin7-supply = <{bob_ph}>;

\t\t\t\t\tregulators {{

\t\t\t\t\t\tWL_LDO1_j {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO1_j";
\t\t\t\t\t\t\tregulator-min-microvolt = <0xf4240>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0xf4240>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo1_j}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO2_j {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO2_j";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x124f80>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x124f80>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo2_j}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO3_j {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO3_j";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x2ac920>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2ac920>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo3_j}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO4_j {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO4_j";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x2932e0>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2932e0>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo4_j}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO5_j {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO5_j";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x2ac920>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2ac920>;
\t\t\t\t\t\t\tphandle = <{ph_wl_ldo5_j}>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO6_j {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO6_j";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x16e360>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2ac920>;
\t\t\t\t\t\t}};

\t\t\t\t\t\tWL_LDO7_j {{
\t\t\t\t\t\t\tregulator-name = "WL_LDO7_j";
\t\t\t\t\t\t\tregulator-min-microvolt = <0x16e360>;
\t\t\t\t\t\t\tregulator-max-microvolt = <0x2f4d60>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};
\t\t\t}};

"""
    dts, n = re.subn(r'(\t\tgeniqup@8c0000 \{[\s\S]*?)(\t\t\ti2c@898000 \{)', r'\1' + i2c7_node + r'\2', dts, count=1)
    if n != 1:
        raise SystemExit("failed to insert i2c@880000 inside geniqup@8c0000")

    cci0_node = f"""\t\tcci@ac15000 {{
\t\t\tcompatible = "qcom,milos-cci", "qcom,msm8996-cci";
\t\t\treg = <0x0ac15000 0x00001000>;
\t\t\tinterrupts = <0x00 0x1aa 0x01>;
\t\t\tpower-domains = <{camcc_ph} 0x00>;
\t\t\tclocks = <{camcc_ph} 0x47 {camcc_ph} 0x1e {camcc_ph} 0x19>;
\t\t\tclock-names = "soc_ahb", "cpas_ahb", "cci";
\t\t\tpinctrl-0 = <{ph_cci0_0_act} {ph_cci0_1_act}>;
\t\t\tpinctrl-1 = <{ph_cci0_0_slp} {ph_cci0_1_slp}>;
\t\t\tpinctrl-names = "default", "sleep";
\t\t\t#address-cells = <0x01>;
\t\t\t#size-cells = <0x00>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{cci0_ph}>;

\t\t\ti2c-bus@0 {{
\t\t\t\treg = <0x00>;
\t\t\t\tclock-frequency = <0xf4240>;
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;

\t\t\t\tcamera@10 {{
\t\t\t\t\tcompatible = "samsung,s5kgnj";
\t\t\t\t\treg = <0x10>;
\t\t\t\t\tclocks = <{camcc_ph} 0x36>;
\t\t\t\t\tassigned-clocks = <{camcc_ph} 0x36>;
\t\t\t\t\tassigned-clock-rates = <0x0124f800>;
\t\t\t\t\tpinctrl-0 = <{ph_mclk0_pins}>;
\t\t\t\t\tpinctrl-names = "default";
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x28 0x01>;
\t\t\t\t\tafvdd-supply = <{ph_wl_ldo6}>;
\t\t\t\t\tvdda-supply = <{ph_wl_ldo3}>;
\t\t\t\t\tvddd-supply = <{ph_wl_ldo1}>;
\t\t\t\t\tvddio-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tlens-focus = <{ph_vcm_wide}>;
\t\t\t\t\torientation = <0x01>;
\t\t\t\t\trotation = <0x5a>;

\t\t\t\t\tport {{

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tbus-type = <0x01>;
\t\t\t\t\t\t\tdata-lanes = <0x01 0x02 0x03>;
\t\t\t\t\t\t\tlink-frequencies = /bits/ 64 <0x48ab8400>;
\t\t\t\t\t\t\tremote-endpoint = <{ph_csiphy0_ep}>;
\t\t\t\t\t\t\tphandle = <{ph_gnj_ep}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\teeprom@50 {{
\t\t\t\t\tcompatible = "atmel,24c64";
\t\t\t\t\treg = <0x50>;
\t\t\t\t\tpagesize = <0x20>;
\t\t\t\t\tread-only;
\t\t\t\t\tvcc-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tlabel = "cam-eeprom-wide";
\t\t\t\t}};

\t\t\t\tvcm@c {{
\t\t\t\t\tcompatible = "awinic,aw86016";
\t\t\t\t\treg = <0x0c>;
\t\t\t\t\tvdd-supply = <{ph_wl_ldo5}>;
\t\t\t\t\tvio-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tphandle = <{ph_vcm_wide}>;
\t\t\t\t}};
\t\t\t}};

\t\t\ti2c-bus@1 {{
\t\t\t\treg = <0x01>;
\t\t\t\tclock-frequency = <0xf4240>;
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;

\t\t\t\tcamera@3d {{
\t\t\t\t\tcompatible = "samsung,s5kjn1";
\t\t\t\t\treg = <0x3d>;
\t\t\t\t\tclocks = <{camcc_ph} 0x38>;
\t\t\t\t\tassigned-clocks = <{camcc_ph} 0x38>;
\t\t\t\t\tassigned-clock-rates = <0x016e3600>;
\t\t\t\t\tpinctrl-0 = <{ph_mclk1_pins}>;
\t\t\t\t\tpinctrl-names = "default";
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x29 0x01>;
\t\t\t\t\tvdda-supply = <{ph_wl_ldo7}>;
\t\t\t\t\tvddd-supply = <{ph_wl_ldo2}>;
\t\t\t\t\tvddio-supply = <{ph_wl_ldo4}>;
\t\t\t\t\torientation = <0x00>;
\t\t\t\t\trotation = <0x10e>;

\t\t\t\t\tport {{

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tdata-lanes = <0x01 0x02 0x03 0x04>;
\t\t\t\t\t\t\tlink-frequencies = /bits/ 64 <0x29b92700>;
\t\t\t\t\t\t\tremote-endpoint = <{ph_csiphy1_ep}>;
\t\t\t\t\t\t\tphandle = <{ph_front_ep}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\teeprom@52 {{
\t\t\t\t\tcompatible = "atmel,24c64";
\t\t\t\t\treg = <0x52>;
\t\t\t\t\tpagesize = <0x20>;
\t\t\t\t\tread-only;
\t\t\t\t\tvcc-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tlabel = "cam-eeprom-front";
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,cci0@ac15000 \{$', cci0_node)
    dts = dts.replace('"/soc/qcom,cci0@ac15000"', '"/soc/cci@ac15000"')

    cci1_and_camss = f"""\t\tcci@ac16000 {{
\t\t\tcompatible = "qcom,milos-cci", "qcom,msm8996-cci";
\t\t\treg = <0x0ac16000 0x00001000>;
\t\t\tinterrupts = <0x00 0x1ab 0x01>;
\t\t\tpower-domains = <{camcc_ph} 0x00>;
\t\t\tclocks = <{camcc_ph} 0x47 {camcc_ph} 0x1e {camcc_ph} 0x1b>;
\t\t\tclock-names = "soc_ahb", "cpas_ahb", "cci";
\t\t\tpinctrl-0 = <{ph_cci1_0_act} {ph_cci1_1_act}>;
\t\t\tpinctrl-1 = <{ph_cci1_0_slp} {ph_cci1_1_slp}>;
\t\t\tpinctrl-names = "default", "sleep";
\t\t\t#address-cells = <0x01>;
\t\t\t#size-cells = <0x00>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{cci1_ph}>;

\t\t\ti2c-bus@0 {{
\t\t\t\treg = <0x00>;
\t\t\t\tclock-frequency = <0xf4240>;
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;

\t\t\t\tcamera@29 {{
\t\t\t\t\tcompatible = "sony,imx882";
\t\t\t\t\treg = <0x29>;
\t\t\t\t\tclocks = <{camcc_ph} 0x3a>;
\t\t\t\t\tassigned-clocks = <{camcc_ph} 0x3a>;
\t\t\t\t\tassigned-clock-rates = <0x0124f800>;
\t\t\t\t\tpinctrl-0 = <{ph_mclk2_pins}>;
\t\t\t\t\tpinctrl-names = "default";
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x2a 0x01>;
\t\t\t\t\tavdd-supply = <{ph_wl_ldo3_j}>;
\t\t\t\t\tdvdd-supply = <{ph_wl_ldo1_j}>;
\t\t\t\t\tdovdd-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tlens-focus = <{ph_vcm_tele}>;
\t\t\t\t\torientation = <0x01>;
\t\t\t\t\trotation = <0x5a>;

\t\t\t\t\tport {{

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tbus-type = <0x01>;
\t\t\t\t\t\t\tdata-lanes = <0x01 0x02 0x03>;
\t\t\t\t\t\t\tlink-frequencies = /bits/ 64 <0x3cd82c00>;
\t\t\t\t\t\t\tremote-endpoint = <{ph_csiphy2_ep}>;
\t\t\t\t\t\t\tphandle = <{ph_imx882_ep}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\teeprom@51 {{
\t\t\t\t\tcompatible = "atmel,24c64";
\t\t\t\t\treg = <0x51>;
\t\t\t\t\tpagesize = <0x20>;
\t\t\t\t\tread-only;
\t\t\t\t\tvcc-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tlabel = "cam-eeprom-tele";
\t\t\t\t}};

\t\t\t\tvcm@74 {{
\t\t\t\t\tcompatible = "asahi-kasei,ak7316";
\t\t\t\t\treg = <0x74>;
\t\t\t\t\tvdd-supply = <{ph_wl_ldo5_j}>;
\t\t\t\t\tvio-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tphandle = <{ph_vcm_tele}>;
\t\t\t\t}};
\t\t\t}};

\t\t\ti2c-bus@1 {{
\t\t\t\treg = <0x01>;
\t\t\t\tclock-frequency = <0xf4240>;
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;

\t\t\t\tcamera@1a {{
\t\t\t\t\tcompatible = "sony,imx355";
\t\t\t\t\treg = <0x1a>;
\t\t\t\t\tclocks = <{camcc_ph} 0x3c>;
\t\t\t\t\tassigned-clocks = <{camcc_ph} 0x3c>;
\t\t\t\t\tassigned-clock-rates = <0x0124f800>;
\t\t\t\t\tpinctrl-0 = <{ph_mclk3_pins}>;
\t\t\t\t\tpinctrl-names = "default";
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x2b 0x01>;
\t\t\t\t\tavdd-supply = <{ph_wl_ldo4_j}>;
\t\t\t\t\tdvdd-supply = <{ph_wl_ldo2_j}>;
\t\t\t\t\tdovdd-supply = <{ph_wl_ldo4}>;

\t\t\t\t\tport {{

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tdata-lanes = <0x01 0x02 0x03 0x04>;
\t\t\t\t\t\t\tlink-frequencies = /bits/ 64 <0x15752a00>;
\t\t\t\t\t\t\tremote-endpoint = <{ph_csiphy3_ep}>;
\t\t\t\t\t\t\tphandle = <{ph_imx355_ep}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\teeprom@53 {{
\t\t\t\t\tcompatible = "atmel,24c64";
\t\t\t\t\treg = <0x53>;
\t\t\t\t\tpagesize = <0x20>;
\t\t\t\t\tread-only;
\t\t\t\t\tvcc-supply = <{ph_wl_ldo4}>;
\t\t\t\t\tlabel = "cam-eeprom-uw";
\t\t\t\t}};
\t\t\t}};
\t\t}};

\t\tisp@ac62000 {{
\t\t\tcompatible = "qcom,milos-camss";
\t\t\treg = <0x0ac62000 0x00001000>,
\t\t\t      <0x0ac71000 0x00001000>,
\t\t\t      <0x0ac80000 0x00001000>,
\t\t\t      <0x0ace4000 0x00002000>,
\t\t\t      <0x0ace6000 0x00002000>,
\t\t\t      <0x0ace8000 0x00002000>,
\t\t\t      <0x0acea000 0x00002000>,
\t\t\t      <0x0ac63800 0x0000b800>,
\t\t\t      <0x0ac72800 0x0000b800>,
\t\t\t      <0x0ac81800 0x0000b800>;
\t\t\treg-names = "csid0", "csid1", "csid2",
\t\t\t\t    "csiphy0", "csiphy1", "csiphy2", "csiphy3",
\t\t\t\t    "vfe0", "vfe1", "vfe2";
\t\t\tclocks = <{camcc_ph} 0x47 {camcc_ph} 0x1e {camcc_ph} 0x1d
\t\t\t\t  {camcc_ph} 0x15 {camcc_ph} 0x18 {camcc_ph} 0x17
\t\t\t\t  {camcc_ph} 0x2b {camcc_ph} 0x23
\t\t\t\t  {camcc_ph} 0x2c {camcc_ph} 0x25
\t\t\t\t  {camcc_ph} 0x2d {camcc_ph} 0x27
\t\t\t\t  {camcc_ph} 0x2e {camcc_ph} 0x29
\t\t\t\t  {camcc_ph} 0x4d {camcc_ph} 0x53 {camcc_ph} 0x59
\t\t\t\t  {camcc_ph} 0x4a {camcc_ph} 0x49 {camcc_ph} 0x4c
\t\t\t\t  {camcc_ph} 0x50 {camcc_ph} 0x4f {camcc_ph} 0x52
\t\t\t\t  {camcc_ph} 0x56 {camcc_ph} 0x55 {camcc_ph} 0x58>;
\t\t\tclock-names = "soc_ahb", "cpas_ahb", "core_ahb",
\t\t\t\t      "camnoc_axi_hf", "camnoc_rt_axi", "camnoc_nrt_axi",
\t\t\t\t      "csiphy0", "csiphy0_timer",
\t\t\t\t      "csiphy1", "csiphy1_timer",
\t\t\t\t      "csiphy2", "csiphy2_timer",
\t\t\t\t      "csiphy3", "csiphy3_timer",
\t\t\t\t      "csi0", "csi1", "csi2",
\t\t\t\t      "vfe0", "vfe0_ahb", "vfe0_cphy_rx",
\t\t\t\t      "vfe1", "vfe1_ahb", "vfe1_cphy_rx",
\t\t\t\t      "vfe2", "vfe2_ahb", "vfe2_cphy_rx";
\t\t\tinterrupts = <0x00 0x1d0 0x01>,
\t\t\t\t     <0x00 0x1d2 0x01>,
\t\t\t\t     <0x00 0xcb 0x01>,
\t\t\t\t     <0x00 0x1dd 0x01>,
\t\t\t\t     <0x00 0x1de 0x01>,
\t\t\t\t     <0x00 0x1df 0x01>,
\t\t\t\t     <0x00 0x1c0 0x01>,
\t\t\t\t     <0x00 0x25a 0x01>,
\t\t\t\t     <0x00 0x25c 0x01>,
\t\t\t\t     <0x00 0x2b0 0x01>;
\t\t\tinterrupt-names = "csid0", "csid1", "csid2",
\t\t\t\t\t  "csiphy0", "csiphy1", "csiphy2", "csiphy3",
\t\t\t\t\t  "vfe0", "vfe1", "vfe2";
\t\t\tinterconnects = <{gem_noc_ph} 0x02 0x07 {cnoc_cfg_ph} 0x03 0x07
\t\t\t\t\t {mmss_noc_ph} 0x00 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\tinterconnect-names = "ahb", "hf_mnoc";
\t\t\tiommus = <{smmu_ph} 0x880 0x20>;
\t\t\tdma-coherent;
\t\t\tpower-domains = <{camcc_ph} 0x00>;
\t\t\tvdd-csiphy-0p9-supply = <{l2b_ph}>;
\t\t\tvdd-csiphy-1p2-supply = <{l4b_ph}>;
\t\t\tstatus = "okay";

\t\t\tports {{
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;

\t\t\t\tport@0 {{
\t\t\t\t\treg = <0x00>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tbus-type = <0x01>;
\t\t\t\t\t\tdata-lanes = <0x00 0x01 0x02>;
\t\t\t\t\t\tremote-endpoint = <{ph_gnj_ep}>;
\t\t\t\t\t\tphandle = <{ph_csiphy0_ep}>;
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tport@1 {{
\t\t\t\t\treg = <0x01>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tclock-lanes = <0x07>;
\t\t\t\t\t\tdata-lanes = <0x00 0x01 0x02 0x03>;
\t\t\t\t\t\tremote-endpoint = <{ph_front_ep}>;
\t\t\t\t\t\tphandle = <{ph_csiphy1_ep}>;
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tport@2 {{
\t\t\t\t\treg = <0x02>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tbus-type = <0x01>;
\t\t\t\t\t\tdata-lanes = <0x00 0x01 0x02>;
\t\t\t\t\t\tremote-endpoint = <{ph_imx882_ep}>;
\t\t\t\t\t\tphandle = <{ph_csiphy2_ep}>;
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tport@3 {{
\t\t\t\t\treg = <0x03>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tclock-lanes = <0x07>;
\t\t\t\t\t\tdata-lanes = <0x00 0x01 0x02 0x03>;
\t\t\t\t\t\tremote-endpoint = <{ph_imx355_ep}>;
\t\t\t\t\t\tphandle = <{ph_csiphy3_ep}>;
\t\t\t\t\t}};
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,cci1@ac16000 \{$', cci1_and_camss)
    dts = dts.replace('"/soc/qcom,cci1@ac16000"', '"/soc/cci@ac16000"')
    return dts


def patch_glyph_leds(dts: str) -> str:
    """Wire Awinic AW20036 36-channel glyph matrix LED controller on i2c7 @ 0x3a."""
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')

    glyph_specs = [
        (0x00, "glyph-1", 0), (0x01, "glyph-1", 1), (0x02, "glyph-1", 2),
        (0x03, "glyph-1", 3), (0x04, "glyph-1", 4), (0x05, "glyph-1", 5),
        (0x06, "glyph-1", 6), (0x07, "glyph-2", 0), (0x08, "glyph-3", 0),
        (0x09, "glyph-3", 1), (0x0a, "glyph-3", 2), (0x0b, "glyph-3", 3),
        (0x0c, "glyph-1", 7), (0x0d, "glyph-1", 8), (0x0e, "glyph-1", 9),
        (0x0f, "glyph-1", 10), (0x10, "glyph-1", 11), (0x11, "glyph-1", 12),
        (0x12, "glyph-1", 13), (0x13, "glyph-2", 1), (0x14, "glyph-2", 2),
        (0x15, "glyph-3", 4), (0x16, "glyph-3", 5), (0x17, "glyph-3", 6),
        (0x18, "glyph-1", 14), (0x19, "glyph-1", 15), (0x1a, "glyph-1", 16),
        (0x1b, "glyph-1", 17), (0x1c, "glyph-1", 18), (0x1d, "glyph-1", 19),
        (0x1e, "glyph-2", 3), (0x1f, "glyph-2", 4), (0x20, "glyph-3", 7),
        (0x21, "glyph-3", 8), (0x22, "glyph-3", 9), (0x23, "glyph-3", 10),
    ]

    led_children = "\n\n".join(
        f"""\t\t\t\t\tled@{reg:x} {{
\t\t\t\t\t\treg = <0x{reg:02x}>;
\t\t\t\t\t\tcolor = <0x00>;
\t\t\t\t\t\tfunction = "{fn}";
\t\t\t\t\t\tfunction-enumerator = <0x{enum:02x}>;
\t\t\t\t\t\tled-max-microamp = <0x19a0>;
\t\t\t\t\t}};"""
        for reg, fn, enum in glyph_specs
    )

    aw20036_node = f"""\t\t\t\tled-controller@3a {{
\t\t\t\t\tcompatible = "awinic,aw20036";
\t\t\t\t\treg = <0x3a>;
\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t#size-cells = <0x00>;
\t\t\t\t\tenable-gpios = <{tlmm_ph} 0x36 0x00>;

{led_children}
\t\t\t\t}};"""

    dts, n = re.subn(
        r'(\t\t\ti2c@880000 \{[\s\S]*?)(\n\t\t\t\};\n\n\t\t\ti2c@898000 \{)',
        r'\1\n\n' + aw20036_node + r'\2',
        dts,
        count=1,
    )
    if n != 1:
        raise SystemExit("failed to insert led-controller@3a inside i2c@880000")
    return dts


def patch_nfc(dts: str) -> str:
    """Enable i2c@a84000 (i2c1) and wire STMicro ST21NFC controller at 0x08."""
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    clk_virt_ph = get_phandle(dts, r'^\t\tinterconnect@0 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    aggre2_noc_ph = get_phandle(dts, r'^\t\tinterconnect@1700000 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    gpi0_ph = get_phandle(dts, r'^\t\tdma-controller@a00000 \{$')
    (ph_i2c1_dc,) = next_phandles(dts, 1)

    anchor_re = r'(\t\t\tts-active-state \{\n[\s\S]*?\t\t\t\};)'
    pinctrl_extra = f"""\\1

\t\t\tqup-i2c1-data-clk-state {{
\t\t\t\tpins = "gpio4", "gpio5";
\t\t\t\tfunction = "qup0_se1";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-up;
\t\t\t\tphandle = <{ph_i2c1_dc}>;
\t\t\t}};"""
    dts, n = re.subn(anchor_re, pinctrl_extra, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert qup-i2c1-data-clk-state")

    i2c1_node = f"""

\t\t\ti2c@a84000 {{
\t\t\t\tcompatible = "qcom,geni-i2c";
\t\t\t\treg = <0x00a84000 0x00004000>;
\t\t\t\tinterrupts = <0x00 0x209 0x04>;
\t\t\t\tclocks = <{gcc_ph} 0x52>;
\t\t\t\tclock-names = "se";
\t\t\t\tinterconnects = <{clk_virt_ph} 0x00 0x07 {clk_virt_ph} 0x02 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x11 0x03 {aggre2_noc_ph} 0x02 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\t\tinterconnect-names = "qup-core", "qup-config", "qup-memory";
\t\t\t\tdmas = <{gpi0_ph} 0x00 0x01 0x03 {gpi0_ph} 0x01 0x01 0x03>;
\t\t\t\tdma-names = "tx", "rx";
\t\t\t\tpinctrl-0 = <{ph_i2c1_dc}>;
\t\t\t\tpinctrl-names = "default";
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;
\t\t\t\tstatus = "okay";

\t\t\t\tnfc@8 {{
\t\t\t\t\tcompatible = "st,st21nfcc-i2c";
\t\t\t\t\treg = <0x08>;
\t\t\t\t\tinterrupt-parent = <{tlmm_ph}>;
\t\t\t\t\tinterrupts = <0x1f 0x04>;
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x07 0x00>;
\t\t\t\t}};
\t\t\t}};"""

    dts, n = re.subn(
        r'(\t\tgeniqup@ac0000 \{[\s\S]*?\n\t\t\t\};)(\n\t\t\};)',
        r'\1' + i2c1_node + r'\2',
        dts,
        count=1,
    )
    if n != 1:
        raise SystemExit("failed to insert i2c@a84000 inside geniqup@ac0000")
    dts = dts.replace('"/soc/qcom,qupv3_0_geni_se@ac0000/i2c@a84000"', '"/soc/geniqup@ac0000/i2c@a84000"')
    return dts


def patch_i2c8(dts: str) -> str:
    """Enable i2c@884000 (i2c8) and wire AAC RichTap RT6010 haptic controller @ 0x5f."""
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    clk_virt_ph = get_phandle(dts, r'^\t\tinterconnect@0 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    aggre1_noc_ph = get_phandle(dts, r'^\t\tinterconnect@16E0000 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    gpi1_ph = get_phandle(dts, r'^\t\tdma-controller@800000 \{$')
    (ph_i2c8_dc, ph_hap_rst, ph_hap_irq) = next_phandles(dts, 3)

    anchor_re = r'(\t\t\tqup-i2c1-data-clk-state \{\n[\s\S]*?\t\t\t\};)'
    pinctrl_extra = f"""\\1

\t\t\tqup-i2c8-data-clk-state {{
\t\t\t\tpins = "gpio36", "gpio37";
\t\t\t\tfunction = "qup1_se1";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-up;
\t\t\t\tphandle = <{ph_i2c8_dc}>;
\t\t\t}};

\t\t\thaptic-rst-default-state {{
\t\t\t\tpins = "gpio138";
\t\t\t\tfunction = "gpio";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-disable;
\t\t\t\toutput-high;
\t\t\t\tphandle = <{ph_hap_rst}>;
\t\t\t}};

\t\t\thaptic-irq-default-state {{
\t\t\t\tpins = "gpio143";
\t\t\t\tfunction = "gpio";
\t\t\t\tbias-pull-up;
\t\t\t\tinput-enable;
\t\t\t\tphandle = <{ph_hap_irq}>;
\t\t\t}};"""
    dts, n = re.subn(anchor_re, pinctrl_extra, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert qup-i2c8-data-clk-state")

    i2c8_node = f"""\t\t\ti2c@884000 {{
\t\t\t\tcompatible = "qcom,geni-i2c";
\t\t\t\treg = <0x00884000 0x00004000>;
\t\t\t\tinterrupts = <0x00 0x247 0x04>;
\t\t\t\tclocks = <{gcc_ph} 0x64>;
\t\t\t\tclock-names = "se";
\t\t\t\tinterconnects = <{clk_virt_ph} 0x01 0x07 {clk_virt_ph} 0x03 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x12 0x03 {aggre1_noc_ph} 0x00 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\t\tinterconnect-names = "qup-core", "qup-config", "qup-memory";
\t\t\t\tdmas = <{gpi1_ph} 0x00 0x01 0x03 {gpi1_ph} 0x01 0x01 0x03>;
\t\t\t\tdma-names = "tx", "rx";
\t\t\t\tpinctrl-0 = <{ph_i2c8_dc}>;
\t\t\t\tpinctrl-names = "default";
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;
\t\t\t\tstatus = "okay";

\t\t\t\thaptic@5f {{
\t\t\t\t\tcompatible = "ics,rt6010", "ics,haptic_rt";
\t\t\t\t\treg = <0x5f>;
\t\t\t\t\tinterrupt-parent = <{tlmm_ph}>;
\t\t\t\t\tinterrupts = <0x8f 0x08>;
\t\t\t\t\treset-gpios = <{tlmm_ph} 0x8a 0x01>;
\t\t\t\t\tpinctrl-0 = <{ph_hap_rst} {ph_hap_irq}>;
\t\t\t\t\tpinctrl-names = "default";
\t\t\t\t\tics,f0-decihz = <0x6a4>;
\t\t\t\t\tics,boost-microvolt = <0x81b320>;
\t\t\t\t\tics,max-gain = <0x80>;
\t\t\t\t}};
\t\t\t}};

"""
    dts, n = re.subn(
        r'(\t\tgeniqup@8c0000 \{[\s\S]*?)(\t\t\ti2c@898000 \{)',
        r'\1' + i2c8_node + r'\2',
        dts,
        count=1,
    )
    if n != 1:
        raise SystemExit("failed to insert i2c@884000 inside geniqup@8c0000")
    dts = dts.replace('"/soc/qcom,qupv3_1_geni_se@8c0000/i2c@884000"', '"/soc/geniqup@8c0000/i2c@884000"')
    return dts


def patch_fingerprint(dts: str) -> str:
    """Wire Goodix optical fingerprint platform node (tlmm 75 IRQ, tlmm 76 reset, vreg_l23b)."""
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    l23b_ph = get_phandle(dts, r'^\t\t\t\tldo23 \{$')
    (ph_fp_int,) = next_phandles(dts, 1)

    anchor_re = r'(\t\t\tqup-i2c8-data-clk-state \{\n[\s\S]*?\t\t\t\};)'
    pinctrl_extra = f"""\\1

\t\t\tfp-int-default-state {{
\t\t\t\tpins = "gpio75";
\t\t\t\tfunction = "gpio";
\t\t\t\tdrive-strength = <0x02>;
\t\t\t\tbias-pull-down;
\t\t\t\tinput-enable;
\t\t\t\tphandle = <{ph_fp_int}>;
\t\t\t}};"""
    dts, n = re.subn(anchor_re, pinctrl_extra, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert fp-int-default-state")

    fp_node = f"""\tfingerprint {{
\t\tcompatible = "goodix,gf3626", "goodix,fingerprint";
\t\tinterrupt-parent = <{tlmm_ph}>;
\t\tinterrupts = <0x4b 0x01>;
\t\treset-gpios = <{tlmm_ph} 0x4c 0x01>;
\t\tvdd-supply = <{l23b_ph}>;
\t\tfirmware-name = "goodixfp";
\t\tpinctrl-names = "default";
\t\tpinctrl-0 = <{ph_fp_int}>;
\t}};

\tsoc {{"""
    dts, n = re.subn(r'^\tsoc \{$', fp_node, dts, count=1, flags=re.M)
    if n != 1:
        raise SystemExit("failed to insert /fingerprint before /soc")
    return dts


def patch_mpss(dts: str) -> str:
    """Enable mainline MPSS PAS remoteproc and glink-edge for mb003."""
    intc_ph = get_phandle(dts, r'^\t\tinterrupt-controller@17100000 \{$')
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    rpmhpd_ph = get_phandle(dts, r'^\t\t\tpower-controller \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    aoss_qmp_ph = get_phandle(dts, r'^\t\tpower-controller@c300000 \{$')
    ipcc_ph = get_phandle(dts, r'^\t\tqcom,ipcc@405000 \{$')
    mpss_mem_ph = get_phandle(dts, r'^\t\tmpss_region@8ac00000 \{$')

    smp2p_start = dts.find("\t\tqcom,smp2p-modem {")
    if smp2p_start < 0:
        raise SystemExit("failed to find qcom,smp2p-modem block")
    smp2p_end = dts.find("\n\t\t};", smp2p_start)
    if smp2p_end < 0:
        raise SystemExit("failed to find end of qcom,smp2p-modem block")
    mpss_smp2p_blk = dts[smp2p_start:smp2p_end + 4]
    mpss_out_ph = get_phandle(mpss_smp2p_blk, r'^\t\t\tmaster-kernel \{$')
    mpss_in_ph = get_phandle(mpss_smp2p_blk, r'^\t\t\tslave-kernel \{$')

    mpss_ph = get_phandle(dts, r'^\t\tremoteproc-mss@04080000 \{$')
    mpss_new = f"""\t\tremoteproc@4080000 {{
\t\t\tcompatible = "qcom,milos-mpss-pas";
\t\t\treg = <0x04080000 0x10000>;
\t\t\tinterrupts-extended = <{intc_ph} 0x00 0x108 0x01 {mpss_in_ph} 0x00 0x01 {mpss_in_ph} 0x01 0x01 {mpss_in_ph} 0x02 0x01 {mpss_in_ph} 0x03 0x01 {mpss_in_ph} 0x07 0x01>;
\t\t\tinterrupt-names = "wdog", "fatal", "ready", "handover", "stop-ack", "shutdown-ack";
\t\t\tclocks = <{rpmhcc_ph} 0x00>;
\t\t\tclock-names = "xo";
\t\t\tpower-domains = <{rpmhpd_ph} 0x00 {rpmhpd_ph} 0x0c>;
\t\t\tpower-domain-names = "cx", "mss";
\t\t\tinterconnects = <{mc_virt_ph} 0x00 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\tmemory-region = <{mpss_mem_ph}>;
\t\t\tqcom,qmp = <{aoss_qmp_ph}>;
\t\t\tqcom,smem-states = <{mpss_out_ph} 0x00>;
\t\t\tqcom,smem-state-names = "stop";
\t\t\tstatus = "okay";
\t\t\tphandle = <{mpss_ph}>;

\t\t\tglink-edge {{
\t\t\t\tinterrupts-extended = <{ipcc_ph} 0x02 0x00 0x01>;
\t\t\t\tmboxes = <{ipcc_ph} 0x02 0x00>;
\t\t\t\tlabel = "mpss";
\t\t\t\tqcom,remote-pid = <0x01>;
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tremoteproc-mss@04080000 \{$', mpss_new)
    dts = dts.replace('"/soc/remoteproc-mss@04080000/glink-edge"', '"/soc/remoteproc@4080000/glink-edge"')
    dts = dts.replace('"/soc/remoteproc-mss@04080000"', '"/soc/remoteproc@4080000"')
    return dts


def patch_cdsp(dts: str) -> str:
    """Enable mainline CDSP PAS remoteproc, glink-edge, and FastRPC compute-cb nodes for mb003."""
    intc_ph = get_phandle(dts, r'^\t\tinterrupt-controller@17100000 \{$')
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    rpmhpd_ph = get_phandle(dts, r'^\t\t\tpower-controller \{$')
    nsp_noc_ph = get_phandle(dts, r'^\t\tinterconnect@320C0000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    aoss_qmp_ph = get_phandle(dts, r'^\t\tpower-controller@c300000 \{$')
    ipcc_ph = get_phandle(dts, r'^\t\tqcom,ipcc@405000 \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    cdsp_mem_ph = get_phandle(dts, r'^\t\tcdsp_region@9db00000 \{$')
    cdsp_dtb_mem_ph = get_phandle(dts, r'^\t\tq6_cdsp_dtb_region@9ea00000 \{$')

    m_cdsp_smp2p = re.search(r'^\t\tqcom,smp2p-cdsp \{[\s\S]*?^\t\t\};', dts, re.M)
    if not m_cdsp_smp2p:
        raise SystemExit("failed to find qcom,smp2p-cdsp block")
    cdsp_smp2p_blk = m_cdsp_smp2p.group(0)
    cdsp_out_ph = get_phandle(cdsp_smp2p_blk, r'^\t\t\tmaster-kernel \{$')
    cdsp_in_ph = get_phandle(cdsp_smp2p_blk, r'^\t\t\tslave-kernel \{$')

    cdsp_ph = get_phandle(dts, r'^\t\tremoteproc-cdsp@32300000 \{$')
    cb_blocks = "\n\n".join(
        f"""\t\t\t\t\tcompute-cb@{idx} {{
\t\t\t\t\t\tcompatible = "qcom,fastrpc-compute-cb";
\t\t\t\t\t\treg = <0x{idx:02x}>;
\t\t\t\t\t\tiommus = <{smmu_ph} 0x{0x0c00 + idx:04x} 0x00>;
\t\t\t\t\t\tdma-coherent;
\t\t\t\t\t}};"""
        for idx in (1, 2, 3, 4, 5, 6, 7, 8, 12)
    )

    cdsp_new = f"""\t\tremoteproc@32300000 {{
\t\t\tcompatible = "qcom,milos-cdsp-pas";
\t\t\treg = <0x32300000 0x00010000>;
\t\t\tinterrupts-extended = <{intc_ph} 0x00 0x242 0x01 {cdsp_in_ph} 0x00 0x01 {cdsp_in_ph} 0x01 0x01 {cdsp_in_ph} 0x02 0x01 {cdsp_in_ph} 0x03 0x01 {cdsp_in_ph} 0x07 0x01>;
\t\t\tinterrupt-names = "wdog", "fatal", "ready", "handover", "stop-ack", "shutdown-ack";
\t\t\tclocks = <{rpmhcc_ph} 0x00>;
\t\t\tclock-names = "xo";
\t\t\tpower-domains = <{rpmhpd_ph} 0x00 {rpmhpd_ph} 0x08>;
\t\t\tpower-domain-names = "cx", "mx";
\t\t\tinterconnects = <{nsp_noc_ph} 0x00 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\tmemory-region = <{cdsp_mem_ph} {cdsp_dtb_mem_ph}>;
\t\t\tqcom,qmp = <{aoss_qmp_ph}>;
\t\t\tqcom,smem-states = <{cdsp_out_ph} 0x00>;
\t\t\tqcom,smem-state-names = "stop";
\t\t\tfirmware-name = "cdsp.mdt", "cdsp_dtb.mdt";
\t\t\tstatus = "okay";
\t\t\tphandle = <{cdsp_ph}>;

\t\t\tglink-edge {{
\t\t\t\tinterrupts-extended = <{ipcc_ph} 0x06 0x00 0x01>;
\t\t\t\tmboxes = <{ipcc_ph} 0x06 0x00>;
\t\t\t\tlabel = "cdsp";
\t\t\t\tqcom,remote-pid = <0x05>;

\t\t\t\tfastrpc {{
\t\t\t\t\tcompatible = "qcom,fastrpc";
\t\t\t\t\tqcom,glink-channels = "fastrpcglink-apps-dsp";
\t\t\t\t\tlabel = "cdsp";
\t\t\t\t\tqcom,non-secure-domain;
\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t#size-cells = <0x00>;

{cb_blocks}
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tremoteproc-cdsp@32300000 \{$', cdsp_new)
    dts = dts.replace('"/soc/remoteproc-cdsp@32300000/glink-edge"', '"/soc/remoteproc@32300000/glink-edge"')
    dts = dts.replace('"/soc/remoteproc-cdsp@32300000"', '"/soc/remoteproc@32300000"')
    return dts


def patch_flash_led(dts: str) -> str:
    """Replace stock qcom,flash_led@ee00 under pmxr2230@1 with mainline leds-qcom-flash node."""
    flash_ph = get_phandle(dts, r'^\t\t\t\tqcom,flash_led@ee00 \{$')
    (ph_flash_led0,) = next_phandles(dts, 1)
    flash_new = f"""\t\t\t\tled-controller@ee00 {{
\t\t\t\t\tcompatible = "qcom,pm7550-flash-led", "qcom,spmi-flash-led";
\t\t\t\t\treg = <0xee00>;
\t\t\t\t\tstatus = "okay";
\t\t\t\t\tphandle = <{flash_ph}>;

\t\t\t\t\tled-0 {{
\t\t\t\t\t\tfunction = "flash";
\t\t\t\t\t\tcolor = <0x00>;
\t\t\t\t\t\tled-sources = <0x01 0x04>;
\t\t\t\t\t\tled-max-microamp = <0x55730>;
\t\t\t\t\t\tflash-max-microamp = <0x16e360>;
\t\t\t\t\t\tflash-max-timeout-us = <0x61a80>;
\t\t\t\t\t\tphandle = <{ph_flash_led0}>;
\t\t\t\t\t}};
\t\t\t\t}};"""
    dts = replace_node_block(dts, r'^\t\t\t\tqcom,flash_led@ee00 \{$', flash_new)
    dts, cam_n = re.subn(
        r'(\t\t\t\t\tcompatible = "samsung,s5kgnj";[\s\S]*?\tlens-focus = <[^>]+>;\n)',
        rf'\1\t\t\t\t\tflash-leds = <{ph_flash_led0}>;\n',
        dts,
        count=1,
    )
    if cam_n != 1:
        raise SystemExit("failed to add flash-leds to s5kgnj node")
    dts = re.sub(
        r'^\t\tpmxr2230_(?:flash[0-3]|torch[0-3]|switch[0-2]) = "[^"]+";\n',
        '',
        dts,
        flags=re.M,
    )
    dts = dts.replace(
        '"/soc/qcom,spmi@c42d000/qcom,pmxr2230@1/qcom,flash_led@ee00"',
        '"/soc/qcom,spmi@c42d000/qcom,pmxr2230@1/led-controller@ee00"',
    )
    return dts


def patch_iris(dts: str) -> str:
    """Replace stock volcano videocc/vidc with mainline qcom,milos-videocc and qcom,milos-iris."""
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    rpmhpd_ph = get_phandle(dts, r'^\t\t\tpower-controller \{$')
    opp_64 = get_phandle(dts, r'^\t\t\t\t\topp-64 \{$')
    opp_128 = get_phandle(dts, r'^\t\t\t\t\topp-128 \{$')
    opp_192 = get_phandle(dts, r'^\t\t\t\t\topp-192 \{$')
    opp_256 = get_phandle(dts, r'^\t\t\t\t\topp-256 \{$')
    opp_384 = get_phandle(dts, r'^\t\t\t\t\topp-384 \{$')
    gcc_ph = get_phandle(dts, r'^\t\tclock-controller@100000 \{$')
    gcc_clocks = get_direct_prop(dts, r'^\t\tclock-controller@100000 \{$', "clocks").split()
    sleep_clk = gcc_clocks[2]
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    cnoc_cfg_ph = get_phandle(dts, r'^\t\tinterconnect@1600000 \{$')
    mmss_noc_ph = get_phandle(dts, r'^\t\tinterconnect@1400000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    videocc_ph = get_phandle(dts, r'^\t\tclock-controller@aaf0000 \{$')
    vidc_ph = get_phandle(dts, r'^\t\tqcom,vidc@aa00000 \{$')
    video_mem_ph = get_phandle(dts, r'^\t\tvideo_region@9d400000 \{$')
    [ph_iris_opp] = next_phandles(dts, 1)

    for legacy_gdsc in (
        r'^\t\tqcom,gdsc@aaf804c \{$',
        r'^\t\tqcom,gdsc@aaf8078 \{$',
        r'^\t\tqcom,gdsc@aaf80a4 \{$',
        r'^\t\tqcom,gdsc@aaf80cc \{$',
        r'^\t\tqcom,gdsc@aaf80f4 \{$',
        r'^\t\tqcom,gdsc@aaf8120 \{$',
    ):
        dts = replace_node_block(dts, legacy_gdsc, "")

    dts = re.sub(
        r'^\t\tvideo_cc_mvs[01]c?(?:_vpp[01])?_gdsc = "[^"]+";\n',
        '',
        dts,
        flags=re.M,
    )

    videocc_new = f"""\t\tclock-controller@aaf0000 {{
\t\t\tcompatible = "qcom,milos-videocc";
\t\t\treg = <0x0aaf0000 0x10000>;
\t\t\tclocks = <{rpmhcc_ph} 0x00 {rpmhcc_ph} 0x01 {sleep_clk} {gcc_ph} 0x9b>;
\t\t\t#clock-cells = <0x01>;
\t\t\t#reset-cells = <0x01>;
\t\t\t#power-domain-cells = <0x01>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{videocc_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tclock-controller@aaf0000 \{$', videocc_new)

    iris_new = f"""\t\tvideo-codec@aa00000 {{
\t\t\tcompatible = "qcom,milos-iris";
\t\t\treg = <0x0aa00000 0xf0000>;
\t\t\tclocks = <{gcc_ph} 0x9c {videocc_ph} 0x07 {videocc_ph} 0x03>;
\t\t\tclock-names = "iface", "core", "vcodec0_core";
\t\t\tdma-coherent;
\t\t\tiommus = <{smmu_ph} 0x1960 0x00 {smmu_ph} 0x1967 0x00>;
\t\t\tinterconnects = <{gem_noc_ph} 0x02 0x03 {cnoc_cfg_ph} 0x19 0x03 {mmss_noc_ph} 0x04 0x07 {mc_virt_ph} 0x01 0x07>;
\t\t\tinterconnect-names = "cpu-cfg", "video-mem";
\t\t\tinterrupts = <0x00 0xae 0x04>;
\t\t\toperating-points-v2 = <{ph_iris_opp}>;
\t\t\tmemory-region = <{video_mem_ph}>;
\t\t\tpower-domains = <{videocc_ph} 0x01 {videocc_ph} 0x00 {rpmhpd_ph} 0x00 {rpmhpd_ph} 0x08>;
\t\t\tpower-domain-names = "venus", "vcodec0", "cx", "mx";
\t\t\tresets = <{gcc_ph} 0x1a {videocc_ph} 0x02>;
\t\t\treset-names = "bus", "core";
\t\t\tstatus = "okay";
\t\t\tphandle = <{vidc_ph}>;

\t\t\topp-table {{
\t\t\t\tcompatible = "operating-points-v2";
\t\t\t\tphandle = <{ph_iris_opp}>;

\t\t\t\topp-240000000 {{
\t\t\t\t\topp-hz = /bits/ 64 <240000000>;
\t\t\t\t\trequired-opps = <{opp_64} {opp_128}>;
\t\t\t\t}};

\t\t\t\topp-338000000 {{
\t\t\t\t\topp-hz = /bits/ 64 <338000000>;
\t\t\t\t\trequired-opps = <{opp_128} {opp_128}>;
\t\t\t\t}};

\t\t\t\topp-366000000 {{
\t\t\t\t\topp-hz = /bits/ 64 <366000000>;
\t\t\t\t\trequired-opps = <{opp_192} {opp_128}>;
\t\t\t\t}};

\t\t\t\topp-444000000 {{
\t\t\t\t\topp-hz = /bits/ 64 <444000000>;
\t\t\t\t\trequired-opps = <{opp_256} {opp_192}>;
\t\t\t\t}};

\t\t\t\topp-552000000 {{
\t\t\t\t\topp-hz = /bits/ 64 <552000000>;
\t\t\t\t\trequired-opps = <{opp_384} {opp_256}>;
\t\t\t\t}};
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,vidc@aa00000 \{$', iris_new)
    dts = dts.replace('"/soc/qcom,vidc@aa00000"', '"/soc/video-codec@aa00000"')
    return dts


def patch_ipa(dts: str) -> str:
    """Replace stock qcom,ipa/ipa_fws/rmnet-ipa with mainline qcom,milos-ipa."""
    intc_ph = get_phandle(dts, r'^\t\tinterrupt-controller@17100000 \{$')
    rpmhcc_ph = get_phandle(dts, r'^\t\t\tclock-controller \{$')
    aggre2_noc_ph = get_phandle(dts, r'^\t\tinterconnect@1700000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t\tinterconnect@1 \{$')
    gem_noc_ph = get_phandle(dts, r'^\t\tinterconnect@24100000 \{$')
    cnoc_main_ph = get_phandle(dts, r'^\t\tinterconnect@1500000 \{$')
    smmu_ph = get_phandle(dts, r'^\t\tapps-smmu@15000000 \{$')
    aoss_qmp_ph = get_phandle(dts, r'^\t\tpower-controller@c300000 \{$')
    ipa_fw_mem_ph = get_phandle(dts, r'^\t\tipa_fw_region@9ea80000 \{$')
    ipa_ph = get_phandle(dts, r'^\t\tqcom,ipa@3E00000 \{$')

    m_smp2p = re.search(r'^\t\tqcom,smp2p-modem \{[\s\S]*?^\t\t\};', dts, re.M)
    if not m_smp2p:
        raise SystemExit("failed to find qcom,smp2p-modem block")
    smp2p_blk = m_smp2p.group(0)
    smp2p_ipa_out_ph = get_phandle(smp2p_blk, r'^\t\t\tqcom,smp2p-ipa-1-out \{$')
    smp2p_ipa_in_ph = get_phandle(smp2p_blk, r'^\t\t\tqcom,smp2p-ipa-1-in \{$')

    [ph_ipa_sram] = next_phandles(dts, 1)

    imem_start, imem_end = find_node_block(dts, r'^\t\tqcom,msm-imem@14680000 \{$')
    imem_blk = dts[imem_start:imem_end]
    imem_blk_new = imem_blk.replace("reg = <0x14680000 0x1000>;", "reg = <0x14680000 0x2c000>;", 1)
    imem_blk_new = imem_blk_new.replace("ranges = <0x00 0x14680000 0x1000>;", "ranges = <0x00 0x14680000 0x2c000>;", 1)
    sram_child = f"""
\t\t\tmodem-tables-sram@3000 {{
\t\t\t\treg = <0x3000 0x2000>;
\t\t\t\tphandle = <{ph_ipa_sram}>;
\t\t\t}};
\t\t}};"""
    if not imem_blk_new.endswith("\n\t\t};"):
        raise SystemExit("unexpected qcom,msm-imem@14680000 block ending")
    imem_blk_new = imem_blk_new[:-len("\t\t};")] + sram_child.lstrip("\n")
    dts = dts[:imem_start] + imem_blk_new + dts[imem_end:]

    dts = replace_node_block(dts, r'^\t\tqcom,ipa_fws \{$', "")
    dts = replace_node_block(dts, r'^\t\tqcom,rmnet-ipa \{$', "")

    ipa_new = f"""\t\tipa@3f40000 {{
\t\t\tcompatible = "qcom,milos-ipa";
\t\t\treg = <0x03f40000 0x10000 0x03f50000 0x5000 0x03e04000 0xfc000>;
\t\t\treg-names = "ipa-reg", "ipa-shared", "gsi";
\t\t\tinterrupts-extended = <{intc_ph} 0x00 0x28e 0x01 {intc_ph} 0x00 0x1b0 0x04 {smp2p_ipa_in_ph} 0x00 0x01 {smp2p_ipa_in_ph} 0x01 0x01>;
\t\t\tinterrupt-names = "ipa", "gsi", "ipa-clock-query", "ipa-setup-ready";
\t\t\tclocks = <{rpmhcc_ph} 0x0c>;
\t\t\tclock-names = "core";
\t\t\tinterconnects = <{aggre2_noc_ph} 0x04 0x07 {mc_virt_ph} 0x01 0x07 {gem_noc_ph} 0x02 0x03 {cnoc_main_ph} 0x04 0x03>;
\t\t\tinterconnect-names = "memory", "config";
\t\t\tiommus = <{smmu_ph} 0x4a0 0x00 {smmu_ph} 0x4a2 0x00>;
\t\t\tmemory-region = <{ipa_fw_mem_ph}>;
\t\t\tqcom,qmp = <{aoss_qmp_ph}>;
\t\t\tqcom,smem-states = <{smp2p_ipa_out_ph} 0x00 {smp2p_ipa_out_ph} 0x01>;
\t\t\tqcom,smem-state-names = "ipa-clock-enabled-valid", "ipa-clock-enabled";
\t\t\tsram = <{ph_ipa_sram}>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ipa_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t\tqcom,ipa@3E00000 \{$', ipa_new)
    dts = dts.replace('"/soc/qcom,ipa@3E00000"', '"/soc/ipa@3f40000"')
    return dts


def patch_vadc(dts: str) -> str:
    """Adapt stock pmk8550 vadc@9000 for mainline qcom-spmi-adc5-gen3 + adc-tm5-gen3 (#31)."""
    start, end = find_node_block(dts, r'^\t{4}vadc@9000 \{$')
    vadc_blk = dts[start:end]
    for unsupported in (r'^\t{5}pm8550b_lite_die_temp \{$', r'^\t{5}pmiv0104_bat_therm \{$'):
        vadc_blk = replace_node_block(vadc_blk, unsupported, "")
    vadc_blk, tm_count = re.subn(
        r'^(\t{6})qcom,adc-tm-type = <0x01>;$',
        r'\1qcom,adc-tm;',
        vadc_blk,
        flags=re.M,
    )
    if tm_count != 11:
        raise SystemExit(f"expected 11 qcom,adc-tm-type channels in vadc@9000, got {tm_count}")
    return dts[:start] + vadc_blk + dts[end:]


def patch_rpmh_stats(dts: str) -> str:
    """Adapt stock sram@c3f0000 for mainline qcom_stats (#32)."""
    start, end = find_node_block(dts, r'^\t{2}sram@c3f0000 \{$')
    sram_blk = dts[start:end]
    sram_blk_new, count = re.subn(
        r'^(\t{3})compatible = "qcom,rpmh-stats-v4";$',
        r'\1compatible = "qcom,rpmh-stats";',
        sram_blk,
        count=1,
        flags=re.M,
    )
    if count != 1:
        raise SystemExit(f"expected compatible = \"qcom,rpmh-stats-v4\" in sram@c3f0000, got {count}")
    return dts[:start] + sram_blk_new + dts[end:]


def patch_usb_typec(dts: str) -> str:
    """Wire FSA4480 SBU mux, Type-C orientation GPIO / ports, and DWC3 usb-role-switch (#33)."""
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    vph_ph = get_phandle(dts, r'^\tregulator-vph-pwr \{$')
    ph_usb_hs, ph_glink_hs, ph_glink_sbu, ph_fsa_sbu = next_phandles(dts, 4)

    # 1. Switch ssusb@a600000 from hardcoded dr_mode = "peripheral" to usb-role-switch + port@0
    s_start, s_end = find_node_block(dts, r'^\t{2}ssusb@a600000 \{$')
    ssusb_blk = dts[s_start:s_end]
    ssusb_blk, n_dr = re.subn(
        r'^(\t{3})dr_mode = "peripheral";$',
        r'\1usb-role-switch;\n\1role-switch-default-mode = "peripheral";',
        ssusb_blk,
        count=1,
        flags=re.M,
    )
    if n_dr != 1:
        raise SystemExit(f'expected dr_mode = "peripheral" in ssusb@a600000, got {n_dr}')
    ssusb_ports = f"""
\t\t\tports {{
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;

\t\t\t\tport@0 {{
\t\t\t\t\treg = <0x00>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tremote-endpoint = <{ph_glink_hs}>;
\t\t\t\t\t\tphandle = <{ph_usb_hs}>;
\t\t\t\t\t}};
\t\t\t\t}};
\t\t\t}};"""
    if not ssusb_blk.endswith("\n\t\t};"):
        raise SystemExit("unexpected ssusb@a600000 closing brace")
    ssusb_blk = ssusb_blk[:-len("\n\t\t};")] + "\n" + ssusb_ports + "\n\t\t};"
    dts = dts[:s_start] + ssusb_blk + dts[s_end:]

    # 2. Add orientation-gpios = <&tlmm 131 GPIO_ACTIVE_HIGH> and connector@0/ports to /pmic-glink
    pmic_glink_new = f"""\tpmic-glink {{
\t\tcompatible = "qcom,milos-pmic-glink", "qcom,sm8550-pmic-glink", "qcom,pmic-glink";
\t\t#address-cells = <0x01>;
\t\t#size-cells = <0x00>;
\t\torientation-gpios = <{tlmm_ph} 0x83 0x00>;
\t\tstatus = "okay";

\t\tconnector@0 {{
\t\t\tcompatible = "usb-c-connector";
\t\t\treg = <0x00>;
\t\t\tpower-role = "dual";
\t\t\tdata-role = "dual";

\t\t\tports {{
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;

\t\t\t\tport@0 {{
\t\t\t\t\treg = <0x00>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tremote-endpoint = <{ph_usb_hs}>;
\t\t\t\t\t\tphandle = <{ph_glink_hs}>;
\t\t\t\t\t}};
\t\t\t\t}};

\t\t\t\tport@1 {{
\t\t\t\t\treg = <0x01>;

\t\t\t\t\tendpoint {{
\t\t\t\t\t\tremote-endpoint = <{ph_fsa_sbu}>;
\t\t\t\t\t\tphandle = <{ph_glink_sbu}>;
\t\t\t\t\t}};
\t\t\t\t}};
\t\t\t}};
\t\t}};
\t}};"""
    dts = replace_node_block(dts, r'^\tpmic-glink \{$', pmic_glink_new)

    # 3. Wire typec-mux@42 (fcs,fsa4480) under i2c@880000
    i_start, i_end = find_node_block(dts, r'^\t{3}i2c@880000 \{$')
    i2c7_blk = dts[i_start:i_end]
    fsa_node = f"""\t\t\t\ttypec-mux@42 {{
\t\t\t\t\tcompatible = "fcs,fsa4480";
\t\t\t\t\treg = <0x42>;
\t\t\t\t\tvcc-supply = <{vph_ph}>;
\t\t\t\t\tmode-switch;
\t\t\t\t\torientation-switch;

\t\t\t\t\tport {{

\t\t\t\t\t\tendpoint {{
\t\t\t\t\t\t\tremote-endpoint = <{ph_glink_sbu}>;
\t\t\t\t\t\t\tphandle = <{ph_fsa_sbu}>;
\t\t\t\t\t\t}};
\t\t\t\t\t}};
\t\t\t\t}};"""
    if not i2c7_blk.endswith("\n\t\t\t};"):
        raise SystemExit("unexpected i2c@880000 closing brace")
    i2c7_blk = i2c7_blk[:-len("\n\t\t\t};")] + "\n\n" + fsa_node + "\n\t\t\t};"
    dts = dts[:i_start] + i2c7_blk + dts[i_end:]

    return dts


def patch_trng(dts: str) -> str:
    """Adapt stock qrng@10c3000 for mainline qcom-rng (qcom,milos-trng / qcom,trng) (#34)."""
    rng_ph = get_phandle(dts, r'^\t{2}qrng@10c3000 \{$')
    rng_new = f"""\t\trng@10c3000 {{
\t\t\tcompatible = "qcom,milos-trng", "qcom,trng";
\t\t\treg = <0x010c3000 0x00001000>;
\t\t\tphandle = <{rng_ph}>;
\t\t}};"""
    dts = replace_node_block(dts, r'^\t{2}qrng@10c3000 \{$', rng_new)
    dts = dts.replace('"/soc/qrng@10c3000"', '"/soc/rng@10c3000"')
    return dts


def patch_lpass_audio(dts: str) -> str:
    """Wire mainline lpass_tlmm, VA/RX/TX macros, SoundWire swr1/swr2, and WCD937x discovery (#36)."""
    tlmm_ph = get_phandle(dts, r'^\t\tpinctrl@f100000 \{$')
    q6prmcc_ph = get_phandle(dts, r'^\t{6}clock-controller \{$')
    l7b_ph = get_reg_phandle(dts, "vreg_l7b")
    l8b_ph = get_reg_phandle(dts, "vreg_l8b")
    bob_ph = get_reg_phandle(dts, "vreg_bob")

    (
        ph_lpass_tlmm,
        ph_tx_swr_act,
        ph_rx_swr_act,
        ph_vamacro,
        ph_rxmacro,
        ph_txmacro,
        ph_swr1,
        ph_swr2,
        ph_wcd_rx,
        ph_wcd_tx,
        ph_wcd,
    ) = next_phandles(dts, 11)

    # Remove downstream spf_core_platform children replaced by mainline /soc nodes
    dts = replace_node_block(dts, r'^\t{3}lpi_pinctrl@3440000 \{$', "")
    dts = replace_node_block(dts, r'^\t{3}lpass-cdc \{$', "")

    lpass_soc_nodes = f"""\t\tpinctrl@3440000 {{
\t\t\tcompatible = "qcom,milos-lpass-lpi-pinctrl";
\t\t\treg = <0x03440000 0x00020000 0x034d0000 0x00010000>;
\t\t\tgpio-controller;
\t\t\t#gpio-cells = <0x02>;
\t\t\tgpio-ranges = <{ph_lpass_tlmm} 0x00 0x00 0x17>;
\t\t\tclocks = <{q6prmcc_ph} 0x66 0x01 {q6prmcc_ph} 0x67 0x01>;
\t\t\tclock-names = "core", "audio";
\t\t\tphandle = <{ph_lpass_tlmm}>;

\t\t\ttx-swr-active-state {{
\t\t\t\tphandle = <{ph_tx_swr_act}>;

\t\t\t\tclk-pins {{
\t\t\t\t\tpins = "gpio0";
\t\t\t\t\tfunction = "swr_tx_clk";
\t\t\t\t\tdrive-strength = <0x04>;
\t\t\t\t\tslew-rate = <0x01>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};

\t\t\t\tdata-pins {{
\t\t\t\t\tpins = "gpio1", "gpio2", "gpio14";
\t\t\t\t\tfunction = "swr_tx_data";
\t\t\t\t\tdrive-strength = <0x04>;
\t\t\t\t\tslew-rate = <0x01>;
\t\t\t\t\tbias-bus-hold;
\t\t\t\t}};
\t\t\t}};

\t\t\trx-swr-active-state {{
\t\t\t\tphandle = <{ph_rx_swr_act}>;

\t\t\t\tclk-pins {{
\t\t\t\t\tpins = "gpio3";
\t\t\t\t\tfunction = "swr_rx_clk";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tslew-rate = <0x01>;
\t\t\t\t\tbias-disable;
\t\t\t\t}};

\t\t\t\tdata-pins {{
\t\t\t\t\tpins = "gpio4", "gpio5";
\t\t\t\t\tfunction = "swr_rx_data";
\t\t\t\t\tdrive-strength = <0x02>;
\t\t\t\t\tslew-rate = <0x01>;
\t\t\t\t\tbias-bus-hold;
\t\t\t\t}};
\t\t\t}};
\t\t}};

\t\tcodec@33f0000 {{
\t\t\tcompatible = "qcom,sm8650-lpass-va-macro", "qcom,sm8550-lpass-va-macro";
\t\t\treg = <0x033f0000 0x00001000>;
\t\t\tclocks = <{q6prmcc_ph} 0x39 0x01 {q6prmcc_ph} 0x66 0x01 {q6prmcc_ph} 0x67 0x01>;
\t\t\tclock-names = "mclk", "macro", "dcodec";
\t\t\t#clock-cells = <0x00>;
\t\t\tclock-output-names = "fsgen";
\t\t\t#sound-dai-cells = <0x01>;
\t\t\tqcom,dmic-sample-rate = <0x927c0>;
\t\t\tphandle = <{ph_vamacro}>;
\t\t}};

\t\tcodec@3200000 {{
\t\t\tcompatible = "qcom,sm8650-lpass-rx-macro", "qcom,sm8550-lpass-rx-macro";
\t\t\treg = <0x03200000 0x00001000>;
\t\t\tclocks = <{q6prmcc_ph} 0x40 0x01 {q6prmcc_ph} 0x66 0x01 {q6prmcc_ph} 0x67 0x01 {ph_vamacro}>;
\t\t\tclock-names = "mclk", "macro", "dcodec", "fsgen";
\t\t\t#clock-cells = <0x00>;
\t\t\tclock-output-names = "mclk";
\t\t\t#sound-dai-cells = <0x01>;
\t\t\tphandle = <{ph_rxmacro}>;
\t\t}};

\t\tsoundwire@3210000 {{
\t\t\tcompatible = "qcom,soundwire-v1.7.0";
\t\t\treg = <0x03210000 0x00010000>;
\t\t\tinterrupts = <0x00 0x9b 0x04>;
\t\t\tclocks = <{ph_rxmacro}>;
\t\t\tclock-names = "iface";
\t\t\tlabel = "RX";
\t\t\tpinctrl-0 = <{ph_rx_swr_act}>;
\t\t\tpinctrl-names = "default";
\t\t\tqcom,din-ports = <0x01>;
\t\t\tqcom,dout-ports = <0x06>;
\t\t\tqcom,ports-sinterval = /bits/ 16 <0x03 0x3f 0x1f 0x03 0x03 0xff 0xff>;
\t\t\tqcom,ports-offset1 = /bits/ 8 <0x00 0x00 0x0b 0x01 0x01 0xff 0xff>;
\t\t\tqcom,ports-offset2 = /bits/ 8 <0x00 0x00 0x0b 0x00 0x00 0xff 0xff>;
\t\t\tqcom,ports-hstart = /bits/ 8 <0xff 0x03 0xff 0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-hstop = /bits/ 8 <0xff 0x06 0xff 0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-word-length = /bits/ 8 <0x01 0x07 0x04 0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-block-pack-mode = /bits/ 8 <0xff 0x00 0x01 0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-block-group-count = /bits/ 8 <0xff 0xff 0xff 0xff 0x00 0xff 0xff>;
\t\t\tqcom,ports-lane-control = /bits/ 8 <0x01 0x00 0x00 0x00 0x00 0xff 0xff>;
\t\t\t#address-cells = <0x02>;
\t\t\t#size-cells = <0x00>;
\t\t\t#sound-dai-cells = <0x01>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ph_swr1}>;

\t\t\tcodec@0,4 {{
\t\t\t\tcompatible = "sdw20217011000";
\t\t\t\treg = <0x00 0x04>;
\t\t\t\tqcom,rx-port-mapping = <0x01 0x02 0x03 0x04 0x05>;
\t\t\t\tqcom,rx-channel-mapping = /bits/ 8 <0x01 0x02 0x01 0x01 0x02 0x01 0x01 0x02>;
\t\t\t\tphandle = <{ph_wcd_rx}>;
\t\t\t}};
\t\t}};

\t\tcodec@3220000 {{
\t\t\tcompatible = "qcom,sm8650-lpass-tx-macro", "qcom,sm8550-lpass-tx-macro";
\t\t\treg = <0x03220000 0x00001000>;
\t\t\tclocks = <{q6prmcc_ph} 0x39 0x01 {q6prmcc_ph} 0x66 0x01 {q6prmcc_ph} 0x67 0x01 {ph_vamacro}>;
\t\t\tclock-names = "mclk", "macro", "dcodec", "fsgen";
\t\t\t#clock-cells = <0x00>;
\t\t\tclock-output-names = "mclk";
\t\t\t#sound-dai-cells = <0x01>;
\t\t\tphandle = <{ph_txmacro}>;
\t\t}};

\t\tsoundwire@33b0000 {{
\t\t\tcompatible = "qcom,soundwire-v1.7.0";
\t\t\treg = <0x033b0000 0x00010000>;
\t\t\tinterrupts = <0x00 0x1f0 0x04 0x00 0x8c 0x04>;
\t\t\tinterrupt-names = "core", "wakeup";
\t\t\tclocks = <{ph_txmacro}>;
\t\t\tclock-names = "iface";
\t\t\tlabel = "TX";
\t\t\tpinctrl-0 = <{ph_tx_swr_act}>;
\t\t\tpinctrl-names = "default";
\t\t\tqcom,din-ports = <0x04>;
\t\t\tqcom,dout-ports = <0x00>;
\t\t\tqcom,ports-sinterval-low = /bits/ 8 <0x01 0x01 0x03 0x03>;
\t\t\tqcom,ports-offset1 = /bits/ 8 <0x01 0x01 0x00 0x01>;
\t\t\tqcom,ports-offset2 = /bits/ 8 <0x00 0x00 0x00 0x00>;
\t\t\tqcom,ports-hstart = /bits/ 8 <0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-hstop = /bits/ 8 <0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-word-length = /bits/ 8 <0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-block-pack-mode = /bits/ 8 <0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-block-group-count = /bits/ 8 <0xff 0xff 0xff 0xff>;
\t\t\tqcom,ports-lane-control = /bits/ 8 <0x00 0x01 0x01 0x00>;
\t\t\t#address-cells = <0x02>;
\t\t\t#size-cells = <0x00>;
\t\t\t#sound-dai-cells = <0x01>;
\t\t\tstatus = "okay";
\t\t\tphandle = <{ph_swr2}>;

\t\t\tcodec@0,3 {{
\t\t\t\tcompatible = "sdw20217011000";
\t\t\t\treg = <0x00 0x03>;
\t\t\t\tqcom,tx-port-mapping = <0x01 0x02 0x03 0x02 0x03>;
\t\t\t\tqcom,tx-channel-mapping = /bits/ 8 <0x01 0x01 0x01 0x01 0x02 0x03 0x03 0x04 0x01 0x02>;
\t\t\t\tphandle = <{ph_wcd_tx}>;
\t\t\t}};
\t\t}};"""

    s_start, _ = find_node_block(dts, r'^\t{2}spf_core_platform \{$')
    dts = dts[:s_start] + lpass_soc_nodes + "\n\n" + dts[s_start:]

    wcd_node = f"""\taudio-codec {{
\t\tcompatible = "qcom,wcd9378-codec";
\t\treset-gpios = <{tlmm_ph} 0xa2 0x01>;
\t\tvdd-buck-supply = <{l8b_ph}>;
\t\tvdd-rxtx-supply = <{l7b_ph}>;
\t\tvdd-io-supply = <{l7b_ph}>;
\t\tvdd-mic-bias-supply = <{bob_ph}>;
\t\tqcom,micbias1-microvolt = <0x29f630>;
\t\tqcom,micbias2-microvolt = <0x2932e0>;
\t\tqcom,micbias3-microvolt = <0x29f630>;
\t\tqcom,mbhc-buttons-vthreshold-microvolt = <0x124f8 0x249f0 0x39dc8 0x7a120 0x7a120 0x7a120 0x7a120 0x7a120>;
\t\tqcom,mbhc-headset-vthreshold-microvolt = <0x19f0a0>;
\t\tqcom,mbhc-headphone-vthreshold-microvolt = <0xc350>;
\t\tqcom,rx-device = <{ph_wcd_rx}>;
\t\tqcom,tx-device = <{ph_wcd_tx}>;
\t\t#sound-dai-cells = <0x01>;
\t\tphandle = <{ph_wcd}>;
\t}};
}};"""
    dts, n = re.subn(r'\n\};\s*\Z', '\n\n' + wcd_node + '\n', dts, count=1)
    if n != 1:
        raise SystemExit("failed to insert root audio-codec node")

    q6apm_ph = get_phandle(dts, r'^\t{5}service@1 \{$')
    q6apmbedai_ph = get_phandle(dts, r'^\t{6}bedais \{$')

    snd_start, snd_end = find_node_block(dts, r'^\tsound \{$')
    snd_blk = dts[snd_start:snd_end]
    routing_prop = """\t\taudio-routing = "IN1_HPHL", "HPHL_OUT",
\t\t\t\t"IN2_HPHR", "HPHR_OUT",
\t\t\t\t"IN3_AUX", "AUX_OUT",
\t\t\t\t"AMIC1", "MIC BIAS1",
\t\t\t\t"AMIC2", "MIC BIAS2",
\t\t\t\t"AMIC3", "MIC BIAS3",
\t\t\t\t"TX SWR_INPUT0", "ADC1_OUTPUT",
\t\t\t\t"TX SWR_INPUT4", "ADC2_OUTPUT",
\t\t\t\t"TX SWR_INPUT8", "ADC3_OUTPUT";"""
    snd_blk, n_pinctrl = re.subn(
        r'^(\t{2}pinctrl-names = "default";)$',
        r'\1\n' + routing_prop,
        snd_blk,
        count=1,
        flags=re.M,
    )
    if n_pinctrl != 1:
        raise SystemExit("failed to insert audio-routing into /sound")

    wcd_dai_links = f"""
\t\twcd-playback-dai-link {{
\t\t\tlink-name = "WCD Playback";

\t\t\tcpu {{
\t\t\t\tsound-dai = <{q6apmbedai_ph} 0x71>;
\t\t\t}};

\t\t\tplatform {{
\t\t\t\tsound-dai = <{q6apm_ph}>;
\t\t\t}};

\t\t\tcodec {{
\t\t\t\tsound-dai = <{ph_wcd} 0x00 {ph_swr1} 0x00 {ph_rxmacro} 0x00>;
\t\t\t}};
\t\t}};

\t\twcd-capture-dai-link {{
\t\t\tlink-name = "WCD Capture";

\t\t\tcpu {{
\t\t\t\tsound-dai = <{q6apmbedai_ph} 0x78>;
\t\t\t}};

\t\t\tplatform {{
\t\t\t\tsound-dai = <{q6apm_ph}>;
\t\t\t}};

\t\t\tcodec {{
\t\t\t\tsound-dai = <{ph_wcd} 0x01 {ph_swr2} 0x00 {ph_txmacro} 0x00>;
\t\t\t}};
\t\t}};

\t\tva-dai-link {{
\t\t\tlink-name = "VA Capture";

\t\t\tcpu {{
\t\t\t\tsound-dai = <{q6apmbedai_ph} 0x6e>;
\t\t\t}};

\t\t\tplatform {{
\t\t\t\tsound-dai = <{q6apm_ph}>;
\t\t\t}};

\t\t\tcodec {{
\t\t\t\tsound-dai = <{ph_vamacro} 0x00>;
\t\t\t}};
\t\t}};"""
    if not snd_blk.endswith("\n\t};"):
        raise SystemExit("unexpected /sound closing brace")
    snd_blk = snd_blk[:-len("\n\t};")] + "\n" + wcd_dai_links + "\n\t};"
    dts = dts[:snd_start] + snd_blk + dts[snd_end:]

    dts = dts.replace('"/soc/spf_core_platform/lpass-cdc/va-macro@33F0000/va_swr_master"', '"/soc/soundwire@33b0000"')
    dts = dts.replace('"/soc/spf_core_platform/lpass-cdc/va-macro@33F0000"', '"/soc/codec@33f0000"')
    dts = dts.replace('"/soc/spf_core_platform/lpass-cdc/rx-macro@3200000/rx_swr_master"', '"/soc/soundwire@3210000"')
    dts = dts.replace('"/soc/spf_core_platform/lpass-cdc/rx-macro@3200000"', '"/soc/codec@3200000"')
    dts = dts.replace('"/soc/spf_core_platform/lpass-cdc/tx-macro@3220000"', '"/soc/codec@3220000"')
    dts = dts.replace('"/soc/spf_core_platform/lpi_pinctrl@3440000"', '"/soc/pinctrl@3440000"')
    return dts


def patch_bwmon(dts: str) -> str:
    """Adapt stock qcom,bwmon-ddr@24091000 for mainline icc-bwmon (#42)."""
    bwmon_ph = get_phandle(dts, r'^\t{2}qcom,bwmon-ddr@24091000 \{$')
    mc_virt_ph = get_phandle(dts, r'^\t{2}interconnect@1 \{$')
    (opp_ph,) = next_phandles(dts, 1)

    # Stock ddr-freq-table (kHz) x ebi buswidth=4: 547..3196 MHz per-channel peak BW (kB/s)
    opps_kbps = [
        2188000,   # 547.0 MHz
        3072000,   # 768.0 MHz
        4068000,   # 1017.0 MHz
        5414400,   # 1353.6 MHz
        6220000,   # 1555.0 MHz
        6832000,   # 1708.0 MHz
        8368000,   # 2092.0 MHz
        10944000,  # 2736.0 MHz
        12784000,  # 3196.0 MHz
    ]
    opp_nodes = "\n\n".join(
        f"\t\t\t\topp-{i} {{\n\t\t\t\t\topp-peak-kBps = <0x{bw:x}>;\n\t\t\t\t}};"
        for i, bw in enumerate(opps_kbps)
    )

    bwmon_new = f"""\t\tpmu@24091000 {{
\t\t\tcompatible = "qcom,milos-llcc-bwmon", "qcom,sc7280-llcc-bwmon";
\t\t\treg = <0x24091000 0x1000>;
\t\t\tinterrupts = <0x00 0x51 0x04>;
\t\t\tinterconnects = <{mc_virt_ph} 0x00 0x03 {mc_virt_ph} 0x01 0x03>;
\t\t\toperating-points-v2 = <{opp_ph}>;
\t\t\tphandle = <{bwmon_ph}>;

\t\t\topp-table {{
\t\t\t\tcompatible = "operating-points-v2";
\t\t\t\tphandle = <{opp_ph}>;

{opp_nodes}
\t\t\t}};
\t\t}};"""
    dts = replace_node_block(dts, r'^\t{2}qcom,bwmon-ddr@24091000 \{$', bwmon_new)
    dts = dts.replace('"/soc/qcom,bwmon-ddr@24091000"', '"/soc/pmu@24091000"')
    return dts


def patch_cpu_thermal(dts: str) -> str:
    """Wire passive 90C trips and cpufreq cooling-maps on all 12 CPU thermal zones (#43)."""
    cpu0_ph = get_phandle(dts, r'^\t{2}cpu@0 \{$')
    cpu4_ph = get_phandle(dts, r'^\t{2}cpu@400 \{$')
    cpu7_ph = get_phandle(dts, r'^\t{2}cpu@700 \{$')

    zone_targets = [
        ("cpu-0-0-0", cpu0_ph),
        ("cpu-0-1-0", cpu0_ph),
        ("cpu-0-2-0", cpu0_ph),
        ("cpu-0-3-0", cpu0_ph),
        ("cpu-1-0-0", cpu4_ph),
        ("cpu-1-0-1", cpu4_ph),
        ("cpu-1-1-0", cpu4_ph),
        ("cpu-1-1-1", cpu4_ph),
        ("cpu-1-2-0", cpu4_ph),
        ("cpu-1-2-1", cpu4_ph),
        ("cpu-1-3-0", cpu7_ph),
        ("cpu-1-3-1", cpu7_ph),
    ]
    trip_phs = next_phandles(dts, len(zone_targets))

    for (zone_name, cpu_ph), trip_ph in zip(zone_targets, trip_phs):
        zone_re = rf'^\t{{3}}{re.escape(zone_name)} \{{$'
        s, e = find_node_block(dts, zone_re)
        block = dts[s:e]

        block = re.sub(
            r'^\t{4}polling-delay-passive = <0x00>;$',
            '\t\t\t\tpolling-delay-passive = <0x0a>;',
            block,
            count=1,
            flags=re.M,
        )

        trips_s, trips_e = find_node_block(block, r'^\t{4}trips \{$')
        trip_node = (
            f"\n\t\t\t\t\tpassive-cfg {{\n"
            f"\t\t\t\t\t\ttemperature = <0x15f90>;\n"
            f"\t\t\t\t\t\thysteresis = <0x7d0>;\n"
            f'\t\t\t\t\t\ttype = "passive";\n'
            f"\t\t\t\t\t\tphandle = <{trip_ph}>;\n"
            f"\t\t\t\t\t}};\n\t\t\t\t}};"
        )
        block = block[:trips_e - 2] + trip_node + block[trips_e:]

        cmap_new = (
            f"\t\t\t\tcooling-maps {{\n\n"
            f"\t\t\t\t\tcpufreq_cdev {{\n"
            f"\t\t\t\t\t\ttrip = <{trip_ph}>;\n"
            f"\t\t\t\t\t\tcooling-device = <{cpu_ph} 0xffffffff 0xffffffff>;\n"
            f"\t\t\t\t\t}};\n"
            f"\t\t\t\t}};"
        )
        if re.search(r'^\t{4}cooling-maps \{$', block, flags=re.M):
            block = replace_node_block(block, r'^\t{4}cooling-maps \{$', cmap_new)
        else:
            block = block[:-5] + "\n" + cmap_new + "\n\t\t\t};"

        dts = dts[:s] + block + dts[e:]

    return dts


def build_hybrid_vendor_boot(stock_vboot_path: pathlib.Path, out_path: pathlib.Path, out_dtb: pathlib.Path | None) -> None:
    raw = stock_vboot_path.read_bytes()
    stock = lzma.decompress(raw) if stock_vboot_path.suffix == ".xz" else raw

    if len(stock) != STOCK_PART_SIZE:
        raise SystemExit(f"stock vendor_boot size {len(stock)} != {STOCK_PART_SIZE}")
    if stock[STOCK_VBMETA_OFF:STOCK_VBMETA_OFF + 4] != b"AVB0" or stock[-64:-60] != b"AVBf":
        raise SystemExit("stock vendor_boot missing expected AVB0/AVBf tail")

    fields = list(struct.unpack_from(VNDRBOOT_HDR_FMT, stock, 0))
    magic, ver, psize, _k, _r, rsz, _cmd, _t, _name, hsz, dtbsz, _dtbaddr, vtab_sz, _vn, _ve, bc_sz = fields
    if magic != b"VNDRBOOT" or ver != 4 or hsz != 2128:
        raise SystemExit("unexpected stock vendor_boot header")

    ramdisk_off = align_up(hsz, psize)
    dtb_off = ramdisk_off + align_up(rsz, psize)
    vtab_off = dtb_off + align_up(dtbsz, psize)
    bc_off = vtab_off + align_up(vtab_sz, psize)

    dtb_parts = split_dtb_bundle(stock[dtb_off:dtb_off + dtbsz])
    if len(dtb_parts) <= VOLCANO_DTB_IDX:
        raise SystemExit(f"expected >= {VOLCANO_DTB_IDX + 1} DTBs in stock vendor_boot, got {len(dtb_parts)}")

    with tempfile.TemporaryDirectory(prefix="sm7635-hybrid-dtb.") as tmpdir:
        tmp = pathlib.Path(tmpdir)
        in_dtb = tmp / "fdt9.dtb"
        in_dts = tmp / "fdt9.dts"
        patched_dts = tmp / "fdt9_hybrid.dts"
        patched_dtb = tmp / "fdt9_hybrid.dtb"

        in_dtb.write_bytes(dtb_parts[VOLCANO_DTB_IDX])
        dts = subprocess.check_output(["dtc", "-q", "-I", "dtb", "-O", "dts", str(in_dtb)], text=True)
        if EXPECTED_MODEL not in dts:
            raise SystemExit(f"DTB index {VOLCANO_DTB_IDX} is not {EXPECTED_MODEL}")

        dts = patch_chosen_and_reserved(dts)
        dts = patch_rpmh_gcc_smmu_usb(dts)
        dts = patch_interconnects(dts)
        dts = patch_tlmm_and_display(dts)
        dts = patch_ufs(dts)
        dts = patch_wpss_wlan(dts)
        dts = patch_gpu(dts)
        dts = patch_reboot_reason(dts)
        dts = patch_adsp(dts)
        dts = patch_touch(dts)
        dts = patch_audio_i2c(dts)
        dts = patch_pmic_glink(dts)
        dts = patch_bluetooth(dts)
        dts = patch_camera(dts)
        dts = patch_glyph_leds(dts)
        dts = patch_nfc(dts)
        dts = patch_i2c8(dts)
        dts = patch_fingerprint(dts)
        dts = patch_mpss(dts)
        dts = patch_cdsp(dts)
        dts = patch_flash_led(dts)
        dts = patch_iris(dts)
        dts = patch_ipa(dts)
        dts = patch_vadc(dts)
        dts = patch_rpmh_stats(dts)
        dts = patch_usb_typec(dts)
        dts = patch_trng(dts)
        dts = patch_lpass_audio(dts)
        dts = patch_bwmon(dts)
        dts = patch_cpu_thermal(dts)

        patched_dts.write_text(dts)
        subprocess.check_call(["dtc", "-q", "-@", "-I", "dts", "-O", "dtb", "-o", str(patched_dtb), str(patched_dts)])
        new_fdt9 = patched_dtb.read_bytes()
        if out_dtb is not None:
            out_dtb.write_bytes(new_fdt9)

    dtb_parts[VOLCANO_DTB_IDX] = new_fdt9
    new_dtb = b"".join(dtb_parts)

    orig_cmd = fields[6].split(b"\x00", 1)[0].decode("ascii")
    patched_cmd = " ".join(
        tok for tok in orig_cmd.split()
        if tok != "nosoftlockup" and not tok.startswith("cpufreq.default_governor=")
    ).encode("ascii")
    if len(patched_cmd) >= 2048:
        raise SystemExit(f"patched vendor cmdline too long ({len(patched_cmd)} B)")
    fields[6] = patched_cmd.ljust(2048, b"\x00")
    fields[10] = len(new_dtb)

    new_hdr = struct.pack(VNDRBOOT_HDR_FMT, *fields)
    prefix = b"".join([
        pad_page(new_hdr, psize),
        pad_page(stock[ramdisk_off:ramdisk_off + rsz], psize),
        pad_page(new_dtb, psize),
        pad_page(stock[vtab_off:vtab_off + vtab_sz], psize),
        pad_page(stock[bc_off:bc_off + bc_sz], psize),
    ])
    if len(prefix) > STOCK_VBMETA_OFF:
        raise SystemExit(f"rebuilt vendor_boot prefix ({len(prefix)} B) exceeds stock AVB0 offset {STOCK_VBMETA_OFF}")

    out = prefix + bytes(STOCK_VBMETA_OFF - len(prefix)) + stock[STOCK_VBMETA_OFF:]
    if len(out) != STOCK_PART_SIZE:
        raise SystemExit(f"unexpected output size {len(out)} != {STOCK_PART_SIZE}")
    out_path.write_bytes(out)


def main() -> None:
    parser = argparse.ArgumentParser(description="Build hybrid Linux 7.3 vendor_boot image for SM7635 / mb003.")
    parser.add_argument("--stock-vendor-boot", required=True, type=pathlib.Path)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("--out-dtb", type=pathlib.Path, default=None, help="Optional path to save patched DTB #9.")
    args = parser.parse_args()
    build_hybrid_vendor_boot(args.stock_vendor_boot, args.output, args.out_dtb)


if __name__ == "__main__":
    main()
