#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Unit tests for Phase 7B.8 G0 lab policy-diff, fail-closed, and invariant helpers."""

from __future__ import annotations

import pathlib
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))
import run_phase7b8_g0_lab as g0  # type: ignore[import-not-found]


def _pack_ebitmap(bits: list[int]) -> bytes:
    nodes: dict[int, int] = {}
    for b in bits:
        start = (b // 64) * 64
        nodes[start] = nodes.get(start, 0) | (1 << (b - start))
    out = bytearray(struct.pack("<III", 64, max(bits, default=0) + 1 if bits else 0, len(nodes)))
    for start in sorted(nodes):
        out.extend(struct.pack("<IQ", start, nodes[start]))
    return bytes(out)


def _build_synthetic_policydb_v30(
    *,
    types: list[tuple[int, str, int]],
    permissive_ids: list[int],
    rules: list[tuple[int, int, int, int, int | tuple[int, int, bytes]]],
    booleans: dict[str, int] | None = None,
) -> bytes:
    buf = bytearray()
    name = b"SE Linux"
    buf.extend(struct.pack("<II", 0xF97CFF8C, len(name)))
    buf.extend(name)
    buf.extend(struct.pack("<IIII", 30, 1, 8, 0))
    buf.extend(_pack_ebitmap([0, 1]))  # polcaps
    buf.extend(_pack_ebitmap(permissive_ids))
    # 0: commons (empty)
    buf.extend(struct.pack("<II", 0, 0))
    # 1: classes (1 class: "file" = 1)
    cls_name = b"file"
    buf.extend(struct.pack("<II", 1, 1))
    buf.extend(struct.pack("<IIIIII", len(cls_name), 0, 1, 1, 1, 0))
    buf.extend(cls_name)
    buf.extend(struct.pack("<II", 4, 1) + b"read")
    buf.extend(struct.pack("<I", 0))  # nvalid
    buf.extend(struct.pack("<IIII", 0, 0, 0, 0))  # defaults
    # 2: roles (empty)
    buf.extend(struct.pack("<II", 0, 0))
    # 3: types
    buf.extend(struct.pack("<II", len(types), len(types)))
    for val, tname, props in types:
        tb = tname.encode("ascii")
        buf.extend(struct.pack("<IIII", len(tb), val, props, 0))
        buf.extend(tb)
    # 4: users (empty)
    buf.extend(struct.pack("<II", 0, 0))
    # 5: booleans
    bmap = booleans or {}
    buf.extend(struct.pack("<II", len(bmap), len(bmap)))
    for idx, (bname, bstate) in enumerate(bmap.items(), start=1):
        bb = bname.encode("ascii")
        buf.extend(struct.pack("<III", idx, bstate, len(bb)))
        buf.extend(bb)
    # 6: levels (empty), 7: categories (empty)
    buf.extend(struct.pack("<II", 0, 0))
    buf.extend(struct.pack("<II", 0, 0))
    # avtab
    buf.extend(struct.pack("<I", len(rules)))
    for stype, ttype, tclass, spec, datum in rules:
        if isinstance(datum, tuple):
            st, dr, perms = datum
            buf.extend(struct.pack("<HHHHBB", stype, ttype, tclass, spec, st, dr))
            buf.extend(perms)
        else:
            buf.extend(struct.pack("<HHHHI", stype, ttype, tclass, spec, datum))
    return bytes(buf)


class G0LabHelpersTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="qiv_g0_test_")
        self.root = pathlib.Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_diff_policydb_v30_exact(self) -> None:
        stock_p = self.root / "stock.policy"
        dev_p = self.root / "dev.policy"
        xp_a = (1, 1, 1, 0x0100, (1, 0x54, b"\x01" + b"\x00" * 31))
        xp_b = (1, 1, 1, 0x0100, (1, 0x89, b"\x02" + b"\x00" * 31))
        stock_p.write_bytes(
            _build_synthetic_policydb_v30(
                types=[(1, "kernel", 1), (2, "su", 1)],
                permissive_ids=[2],
                rules=[(1, 2, 1, 0x0001, 1), xp_a, xp_b],
                booleans={"flag_a": 0},
            )
        )
        dev_p.write_bytes(
            _build_synthetic_policydb_v30(
                types=[(1, "kernel", 1), (2, "su", 1), (3, "magisk", 1)],
                permissive_ids=[2, 3],
                rules=[
                    xp_b,  # reversed xperm order must NOT report spurious modification
                    xp_a,
                    (1, 2, 1, 0x0001, 3),  # modified existing rule
                    (3, 1, 1, 0x0001, 1),  # added magisk rule
                    (1, 1, 1, 0x0001, 1),  # added non-magisk rule
                ],
                booleans={"flag_a": 0},
            )
        )
        diff = g0.diff_policydb_v30(stock_p, dev_p)
        self.assertFalse(diff["policies_identical"])
        self.assertEqual(diff["stock_permissive_domains"], ["su"])
        self.assertEqual(diff["dev_permissive_domains"], ["magisk", "su"])
        self.assertEqual(diff["added_permissive_domains"], ["magisk"])
        self.assertEqual(diff["added_types"], ["magisk"])
        self.assertEqual(diff["added_rule_keys"], 2)
        self.assertEqual(diff["modified_existing_rule_keys"], 1)
        self.assertEqual(diff["removed_rule_keys"], 0)
        self.assertEqual(diff["added_magisk_keys"], 1)
        self.assertEqual(diff["added_non_magisk_keys"], 1)
        self.assertFalse(diff["booleans_changed"])

    def test_run_sepolicy_analyze_fails_closed_without_bash_lc(self) -> None:
        stock_p = self.root / "stock.policy"
        stock_p.write_bytes(
            _build_synthetic_policydb_v30(
                types=[(1, "su", 1)],
                permissive_ids=[1],
                rules=[],
            )
        )
        with mock.patch.object(g0.subprocess, "run") as mock_run:
            mock_run.return_value = subprocess.CompletedProcess(
                args=[], returncode=127, stdout="", stderr="not found"
            )
            with self.assertRaises(g0.LabError):
                g0.run_sepolicy_analyze(stock_p)
            argv = mock_run.call_args.args[0]
            self.assertNotIn("bash", argv)
            self.assertNotIn("-lc", argv)
            self.assertEqual(argv[-1], "permissive")

    def test_verify_control1_invariants(self) -> None:
        good = {
            "getenforce": "Enforcing",
            "selinux_enforce_node": "1",
            "ro_adb_secure": "1",
            "which_su_rc": 1,
            "which_magisk_rc": 1,
            "magisk_v_rc": 127,
            "has_qivroot": False,
            "has_magisk": False,
            "dmesg_audit": {"permissive_count": 0, "qiv_avc_count": 0},
        }
        g0.verify_control1_invariants(good)
        for key, bad_val in (
            ("getenforce", "Permissive"),
            ("selinux_enforce_node", "0"),
            ("ro_adb_secure", "0"),
            ("which_su_rc", 0),
            ("which_magisk_rc", 0),
            ("magisk_v_rc", 0),
            ("has_qivroot", True),
            ("has_magisk", True),
            ("dmesg_audit", {"permissive_count": 1, "qiv_avc_count": 0}),
            ("dmesg_audit", {"permissive_count": 0, "qiv_avc_count": 2}),
        ):
            with self.subTest(key=key):
                mut = dict(good)
                mut[key] = bad_val
                with self.assertRaises(g0.LabError):
                    g0.verify_control1_invariants(mut)

    def test_verify_control3_invariants(self) -> None:
        good = {
            "getenforce": "Enforcing",
            "selinux_enforce_node": "1",
            "magisk_v": "31100",
            "magisk_v_rc": 0,
            "install_magisk_rc": 0,
            "install_probe_a_rc": 0,
            "install_probe_b_rc": 0,
            "adb_su_default": {"rc": 13, "out": "Permission denied"},
            "default_probe_a": {"result": "pkg=com.qivplayer.rootprobe.a mode=su rc=13 out=Permission denied"},
            "default_probe_b": {"result": "pkg=com.qivplayer.rootprobe.b mode=su rc=13 out=Permission denied"},
            "selinux_diff": {"policies_identical": False},
        }
        g0.verify_control3_invariants(good)
        for key, bad_val in (
            ("getenforce", "Permissive"),
            ("magisk_v", "30000"),
            ("magisk_v_rc", 127),
            ("install_magisk_rc", 1),
            ("install_probe_a_rc", 1),
            ("install_probe_b_rc", 1),
            ("adb_su_default", {"rc": 0, "out": "uid=0(root)"}),
            ("default_probe_a", {"result": "pkg=a rc=0 out=uid=0(root)"}),
            ("default_probe_b", {"result": "missing rc field"}),
            ("selinux_diff", None),
        ):
            with self.subTest(key=key):
                mut = dict(good)
                mut[key] = bad_val
                with self.assertRaises(g0.LabError):
                    g0.verify_control3_invariants(mut)

    def test_inspect_stock_userdata_offline_rejects_root_paths(self) -> None:
        fake_img = self.root / "userdata.ext4.img"
        fake_img.write_bytes(b"fake")
        with mock.patch.object(g0.subprocess, "run") as mock_run:
            mock_run.side_effect = [
                subprocess.CompletedProcess([], 0, stdout="clean", stderr=""),
                subprocess.CompletedProcess([], 0, stdout="Inode: 42 Type: directory", stderr=""),
                subprocess.CompletedProcess([], 0, stdout="", stderr="File not found"),
                subprocess.CompletedProcess([], 0, stdout="", stderr="File not found"),
                subprocess.CompletedProcess([], 0, stdout="", stderr="File not found"),
                subprocess.CompletedProcess([], 0, stdout="", stderr="File not found"),
            ]
            with self.assertRaises(g0.LabError):
                g0.inspect_stock_userdata_offline(fake_img)

    def test_inspect_stock_userdata_offline_distinguishes_absent_from_debugfs_error(self) -> None:
        fake_img = self.root / "userdata.ext4.img"
        fake_img.write_bytes(b"fake")
        # Non-zero exit with explicit "File not found" succeeds cleanly.
        with mock.patch.object(g0.subprocess, "run") as mock_run:
            mock_run.side_effect = [
                subprocess.CompletedProcess([], 0, stdout="clean", stderr=""),
                subprocess.CompletedProcess([], 1, stdout="", stderr="/adb/magisk: File not found"),
                subprocess.CompletedProcess([], 1, stdout="", stderr="File not found"),
                subprocess.CompletedProcess([], 1, stdout="", stderr="File not found"),
                subprocess.CompletedProcess([], 1, stdout="", stderr="File not found"),
                subprocess.CompletedProcess([], 1, stdout="", stderr="File not found"),
            ]
            audit = g0.inspect_stock_userdata_offline(fake_img)
            self.assertEqual(audit["e2fsck_exit_code"], 0)

        # Non-zero exit without "File not found" must fail closed.
        with mock.patch.object(g0.subprocess, "run") as mock_run:
            mock_run.side_effect = [
                subprocess.CompletedProcess([], 0, stdout="clean", stderr=""),
                subprocess.CompletedProcess([], 1, stdout="", stderr="stat: Filesystem not open"),
            ]
            with self.assertRaises(g0.LabError):
                g0.inspect_stock_userdata_offline(fake_img)


if __name__ == "__main__":
    unittest.main()
