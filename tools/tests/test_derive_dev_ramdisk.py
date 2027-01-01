#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Unit tests for deterministic Magisk v31.1 developer ramdisk derivation."""

from __future__ import annotations

import gzip
import hashlib
import io
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest
import zipfile

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPT_PATH = REPO_ROOT / "tools" / "derive_dev_ramdisk.py"

sys.path.insert(0, str(REPO_ROOT / "tools"))
try:
    import derive_dev_ramdisk as ddr  # type: ignore[import-not-found]
except ImportError:
    ddr = None  # Expected during TDD RED before implementation exists.


def _build_newc_cpio(entries: list[tuple[str, int, bytes]]) -> bytes:
    """Builds a minimal SVR4 newc (070701) CPIO archive for synthetic tests."""
    out = bytearray()
    ino = 1

    def _emit(name: str, mode: int, data: bytes, entry_ino: int) -> None:
        name_bytes = name.encode("ascii") + b"\x00"
        hdr = (
            "070701"
            f"{entry_ino:08x}"
            f"{mode:08x}"
            f"{0:08x}"
            f"{0:08x}"
            f"{1:08x}"
            f"{0:08x}"
            f"{len(data):08x}"
            f"{0:08x}"
            f"{0:08x}"
            f"{0:08x}"
            f"{0:08x}"
            f"{len(name_bytes):08x}"
            f"{0:08x}"
        ).encode("ascii")
        out.extend(hdr)
        out.extend(name_bytes)
        while len(out) % 4 != 0:
            out.append(0)
        out.extend(data)
        while len(out) % 4 != 0:
            out.append(0)

    for name, mode, data in entries:
        _emit(name, mode, data, ino)
        ino += 1
    _emit("TRAILER!!!", 0, b"", 0)
    return bytes(out)


def _gzip_bytes(raw: bytes, mtime: int = 0) -> bytes:
    buf = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=buf, mtime=mtime) as gz:
        gz.write(raw)
    return buf.getvalue()


def _make_synthetic_apk(path: pathlib.Path, extra_bytes: bytes = b"synthetic") -> tuple[int, str]:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.writestr("lib/x86_64/libmagiskinit.so", b"\x7fELF-magiskinit-" + extra_bytes)
        zf.writestr("lib/x86_64/libmagisk.so", b"\x7fELF-magisk-" + extra_bytes)
        zf.writestr("lib/x86_64/libmagiskboot.so", b"\x7fELF-magiskboot-" + extra_bytes)
        zf.writestr("lib/x86_64/libinit-ld.so", b"\x7fELF-init-ld-" + extra_bytes)
    payload = buf.getvalue()
    path.write_bytes(payload)
    return len(payload), hashlib.sha256(payload).hexdigest()


class DeriveDevRamdiskTests(unittest.TestCase):
    def setUp(self) -> None:
        self.assertIsNotNone(ddr, "tools/derive_dev_ramdisk.py is not implemented yet")
        self.tmp = tempfile.TemporaryDirectory(prefix="qiv_ddr_test_")
        self.root = pathlib.Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-B", str(SCRIPT_PATH), *args],
            capture_output=True,
            text=True,
            check=False,
        )

    def _write_pristine_ramdisk(self, name: str = "pristine.cpio.gz", mtime: int = 123456) -> pathlib.Path:
        entries = [
            ("init", 0o100750, b"#!/bin/sh\n# stock-init\n"),
            ("fstab.qivplayer", 0o100640, b"/dev/block/qiv_blk0 /system erofs ro wait\n"),
            ("dev", 0o040755, b""),
            ("debug_ramdisk", 0o040755, b""),
        ]
        p = self.root / name
        p.write_bytes(_gzip_bytes(_build_newc_cpio(entries), mtime=mtime))
        return p

    def test_rejects_bad_magisk_sha256(self) -> None:
        pristine = self._write_pristine_ramdisk()
        bad_apk = self.root / "bad_magisk.apk"
        _make_synthetic_apk(bad_apk, b"tampered")
        out_rd = self.root / "out.cpio.gz"
        out_manifest = self.root / "out.json"

        res = self._run_cli(
            "--pristine-ramdisk", str(pristine),
            "--magisk-apk", str(bad_apk),
            "--out-ramdisk", str(out_rd),
            "--out-manifest", str(out_manifest),
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse(out_rd.exists())
        self.assertFalse(out_manifest.exists())
        self.assertIn("size mismatch", (res.stderr + res.stdout).lower())

        # Same exact byte size, different content => must fail on SHA-256 check.
        same_size_bad = self.root / "same_size_bad.apk"
        apk_size, _good_sha = _make_synthetic_apk(same_size_bad, b"tampered")
        with self.assertRaises(ddr.DerivationError) as ctx:
            ddr.derive_developer_ramdisk(
                pristine_ramdisk=pristine,
                magisk_apk=same_size_bad,
                out_ramdisk=out_rd,
                out_manifest=out_manifest,
                expected_apk_size=apk_size,
                expected_apk_sha256="0" * 64,
            )
        self.assertIn("sha-256", str(ctx.exception).lower())
        self.assertFalse(out_rd.exists())

    def test_rejects_already_patched_ramdisk(self) -> None:
        apk = self.root / "magisk.apk"
        apk_size, apk_sha = _make_synthetic_apk(apk, b"ok")
        for marker_name in (".backup/init", ".backup/.magisk", "overlay.d/sbin/magisk.xz"):
            with self.subTest(marker=marker_name):
                patched = self.root / f"patched_{hashlib.sha1(marker_name.encode()).hexdigest()[:8]}.cpio.gz"
                entries = [
                    ("init", 0o100750, b"fake-init"),
                    (marker_name, 0o100600, b"marker"),
                ]
                patched.write_bytes(_gzip_bytes(_build_newc_cpio(entries)))
                with self.assertRaises(ddr.DerivationError):
                    ddr.derive_developer_ramdisk(
                        pristine_ramdisk=patched,
                        magisk_apk=apk,
                        out_ramdisk=self.root / "out.cpio.gz",
                        out_manifest=self.root / "out.json",
                        expected_apk_size=apk_size,
                        expected_apk_sha256=apk_sha,
                    )

    def test_deterministic_cpio_normalization(self) -> None:
        apk = self.root / "magisk.apk"
        apk_size, apk_sha = _make_synthetic_apk(apk, b"det")

        rd_a = self.root / "rd_a.cpio.gz"
        rd_b = self.root / "rd_b.cpio.gz"
        entries_order_a = [
            ("fstab.qivplayer", 0o100640, b"/dev/block/qiv_blk0 /system erofs ro wait\n"),
            ("init", 0o100750, b"stock-init-bytes"),
            ("debug_ramdisk", 0o040755, b""),
            ("dev", 0o040755, b""),
        ]
        entries_order_b = list(reversed(entries_order_a))
        rd_a.write_bytes(_gzip_bytes(_build_newc_cpio(entries_order_a), mtime=111111))
        rd_b.write_bytes(_gzip_bytes(_build_newc_cpio(entries_order_b), mtime=999999))

        out_a = self.root / "derived_a.cpio.gz"
        man_a = self.root / "manifest_a.json"
        out_b = self.root / "derived_b.cpio.gz"
        man_b = self.root / "manifest_b.json"

        meta_a = ddr.derive_developer_ramdisk(
            pristine_ramdisk=rd_a,
            magisk_apk=apk,
            out_ramdisk=out_a,
            out_manifest=man_a,
            preinit_device="qiv_blk2",
            expected_apk_size=apk_size,
            expected_apk_sha256=apk_sha,
        )
        meta_b = ddr.derive_developer_ramdisk(
            pristine_ramdisk=rd_b,
            magisk_apk=apk,
            out_ramdisk=out_b,
            out_manifest=man_b,
            preinit_device="qiv_blk2",
            expected_apk_size=apk_size,
            expected_apk_sha256=apk_sha,
        )

        self.assertEqual(out_a.read_bytes(), out_b.read_bytes())
        self.assertEqual(meta_a["derived_ramdisk_sha256"], meta_b["derived_ramdisk_sha256"])
        self.assertTrue(meta_a["reproducible"])
        self.assertTrue(json.loads(man_a.read_text(encoding="utf-8"))["reproducible"])

        # Verify gzip header embeds mtime=0 and normalized entries carry .backup/init + PREINITDEVICE.
        raw_gz = out_a.read_bytes()
        self.assertEqual(raw_gz[4:8], b"\x00\x00\x00\x00")
        entries = ddr.parse_newc_cpio(gzip.decompress(raw_gz))
        by_name = {e.name: e for e in entries}
        self.assertIn("init", by_name)
        self.assertIn(".backup/init", by_name)
        self.assertIn(".backup/.magisk", by_name)
        self.assertIn("overlay.d/sbin/magisk.xz", by_name)
        self.assertIn("overlay.d/sbin/init-ld.xz", by_name)
        self.assertEqual(by_name[".backup/init"].data, b"stock-init-bytes")
        self.assertIn(b"PREINITDEVICE=qiv_blk2", by_name[".backup/.magisk"].data)
        self.assertEqual(by_name["fstab.qivplayer"].data, b"/dev/block/qiv_blk0 /system erofs ro wait\n")
        self.assertTrue(all(e.mtime == 0 for e in entries))
        names = [e.name for e in entries]
        self.assertEqual(names, sorted(names))

    def test_rejects_stock_stage_output_path(self) -> None:
        pristine = self._write_pristine_ramdisk()
        apk = self.root / "magisk.apk"
        apk_size, apk_sha = _make_synthetic_apk(apk, b"guard")
        forbidden_targets = [
            self.root / "stage" / "aosp16" / "android-ramdisk.cpio.gz",
            self.root / "stage" / "aosp16" / "nested" / "out.cpio.gz",
            self.root / "stage" / "aosp16-7b8-stock" / "android-ramdisk.cpio.gz",
            self.root / "QivRoot" / "out.cpio.gz",
            self.root / "QivPlayer" / "instances" / "inst1" / "out.cpio.gz",
        ]
        for target in forbidden_targets:
            with self.subTest(target=str(target)):
                target.parent.mkdir(parents=True, exist_ok=True)
                with self.assertRaises(ddr.DerivationError):
                    ddr.derive_developer_ramdisk(
                        pristine_ramdisk=pristine,
                        magisk_apk=apk,
                        out_ramdisk=target,
                        out_manifest=self.root / "man.json",
                        expected_apk_size=apk_size,
                        expected_apk_sha256=apk_sha,
                    )
                self.assertFalse(target.exists())

    def test_rejects_uncompressed_ramdisk_over_cap(self) -> None:
        apk = self.root / "magisk.apk"
        apk_size, apk_sha = _make_synthetic_apk(apk, b"cap")
        oversized = self.root / "oversized.cpio.gz"
        oversized.write_bytes(_gzip_bytes(b"A" * 2048))
        orig_cap = ddr.MAX_RAMDISK_UNCOMPRESSED_BYTES
        try:
            ddr.MAX_RAMDISK_UNCOMPRESSED_BYTES = 1024
            with self.assertRaises(ddr.DerivationError) as ctx:
                ddr.derive_developer_ramdisk(
                    pristine_ramdisk=oversized,
                    magisk_apk=apk,
                    out_ramdisk=self.root / "out.cpio.gz",
                    out_manifest=self.root / "out.json",
                    expected_apk_size=apk_size,
                    expected_apk_sha256=apk_sha,
                )
            self.assertIn("maximum uncompressed size", str(ctx.exception).lower())
        finally:
            ddr.MAX_RAMDISK_UNCOMPRESSED_BYTES = orig_cap

    def test_rejects_oversized_ramdisk_bound(self) -> None:
        with self.assertRaises(ddr.DerivationError):
            ddr.check_initramfs_size_bound(
                derived_size_bytes=(960 * 1024 * 1024) - 65535,
                committed_ram_bytes=1024 * 1024 * 1024,
            )
        # Exactly at boundary fits with 64 KiB ADB overlay headroom.
        ddr.check_initramfs_size_bound(
            derived_size_bytes=(960 * 1024 * 1024) - 65536,
            committed_ram_bytes=1024 * 1024 * 1024,
        )

    def test_rejects_invalid_preinit_device(self) -> None:
        pristine = self._write_pristine_ramdisk()
        apk = self.root / "magisk.apk"
        apk_size, apk_sha = _make_synthetic_apk(apk, b"dev")
        for bad_dev in ("../evil", "qiv_blk2\nKEEPVERITY=true", "sda;id", ""):
            with self.subTest(dev=bad_dev):
                with self.assertRaises(ddr.DerivationError):
                    ddr.derive_developer_ramdisk(
                        pristine_ramdisk=pristine,
                        magisk_apk=apk,
                        out_ramdisk=self.root / "out.cpio.gz",
                        out_manifest=self.root / "out.json",
                        preinit_device=bad_dev,
                        expected_apk_size=apk_size,
                        expected_apk_sha256=apk_sha,
                    )


if __name__ == "__main__":
    unittest.main()
