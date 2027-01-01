#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Regression tests for Phase 7B.9 shipping preflight guards, kernel assertions, and owner keygen."""

from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest
import zipfile

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
BUILD_KERNEL_SH = REPO_ROOT / "guest" / "kernel" / "scripts" / "build_kernel.sh"
BUILD_AOSP_SH = TOOLS_DIR / "build_aosp16.sh"
CHECK_SHIPPING_PY = TOOLS_DIR / "check_shipping_target_files.py"
KEYGEN_PS1 = TOOLS_DIR / "generate_android_release_keys.ps1"


class ShippingPreflightTests(unittest.TestCase):
    def test_build_kernel_required_y_includes_phase7b_drivers(self) -> None:
        text = BUILD_KERNEL_SH.read_text(encoding="utf-8")
        m = re.search(r"REQUIRED_Y=\((.*?)\)", text, re.DOTALL)
        self.assertIsNotNone(m, "REQUIRED_Y array missing in build_kernel.sh")
        req_block = m.group(1)
        for sym in (
            "CONFIG_QIV_CAMERA",
            "CONFIG_QIV_GNSS",
            "CONFIG_QIV_VIDEO",
            "CONFIG_CRYPTO_ZSTD",
        ):
            self.assertIn(sym, req_block, f"{sym} must be enforced in build_kernel.sh REQUIRED_Y")

    def test_shipping_target_files_checker_rejects_leaks_and_accepts_clean(self) -> None:
        self.assertTrue(CHECK_SHIPPING_PY.is_file(), f"Missing {CHECK_SHIPPING_PY}")

        with tempfile.TemporaryDirectory(prefix="qiv_ship_tf_") as td:
            root = pathlib.Path(td)
            clean_zip = root / "clean-target_files.zip"
            with zipfile.ZipFile(clean_zip, "w") as zf:
                zf.writestr("SYSTEM/priv-app/Settings/Settings.apk", b"ok")
                zf.writestr("SYSTEM/priv-app/QivPrivPrebuilt_QivAppCloner/QivPrivPrebuilt_QivAppCloner.apk", b"ok")
                zf.writestr("SYSTEM/product/app/QivPrebuilt_Chromium/QivPrebuilt_Chromium.apk", b"ok")
                zf.writestr("SYSTEM/system_ext/etc/selinux/system_ext_sepolicy.cil", b"(typeattribute foo)\n")
                zf.writestr("SYSTEM/system_ext/etc/selinux/system_ext_file_contexts", b"/system/bin/sh u:object_r:shell_exec:s0\n")

            res_clean = subprocess.run(
                [sys.executable, str(CHECK_SHIPPING_PY), "--target-files", str(clean_zip)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res_clean.returncode, 0, res_clean.stderr + res_clean.stdout)

            forbidden_entries = [
                ("SYSTEM/product/app/QivRoot/QivRoot.apk", b"apk"),
                ("PRODUCT/app/QivRoot/QivRoot.apk", b"apk"),
                ("SYSTEM/system_ext/bin/qiv_dev_root_provision.sh", b"#!/bin/sh\n"),
                ("SYSTEM/system_ext/etc/init/init.qivplayer.devroot.rc", b"service x\n"),
                ("SYSTEM/product/etc/sysconfig/preinstalled-packages-qivroot.xml", b"<config/>\n"),
                ("SYSTEM/app/QivTestApk/QivTestApk.apk", b"apk"),
                ("SYSTEM/app/QivVkTestApk/QivVkTestApk.apk", b"apk"),
                ("SYSTEM/app/QivArm64GameApk/QivArm64GameApk.apk", b"apk"),
                ("SYSTEM/app/QivVk3DTestApk/QivVk3DTestApk.apk", b"apk"),
                ("SYSTEM/app/QivGles32TestApk/QivGles32TestApk.apk", b"apk"),
                ("SYSTEM/app/QivPageSizeArm64Apk/QivPageSizeArm64Apk.apk", b"apk"),
                ("SYSTEM/app/QivGnssTestApk/QivGnssTestApk.apk", b"apk"),
                ("SYSTEM/app/QivHalProbeApk/QivHalProbeApk.apk", b"apk"),
                ("SYSTEM/app/QivVideoTestApk/QivVideoTestApk.apk", b"apk"),
                ("SYSTEM/lib64/libqiv_ps_4k.so", b"elf"),
                ("SYSTEM/bin/su", b"elf"),
                ("SYSTEM/xbin/su", b"elf"),
                ("SYSTEM/system_ext/etc/selinux/system_ext_sepolicy.cil", b"(type qivroot_status_file)\n"),
                ("SYSTEM/system_ext/etc/selinux/system_ext_file_contexts", b"/data/misc/qivroot u:object_r:qivroot_status_file:s0\n"),
            ]
            for idx, (entry_name, body) in enumerate(forbidden_entries):
                bad_zip = root / f"bad-{idx}.zip"
                with zipfile.ZipFile(bad_zip, "w") as zf:
                    zf.writestr("SYSTEM/priv-app/Settings/Settings.apk", b"ok")
                    zf.writestr(entry_name, body)
                res_bad = subprocess.run(
                    [sys.executable, str(CHECK_SHIPPING_PY), "--target-files", str(bad_zip)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(
                    res_bad.returncode,
                    0,
                    f"Shipping target-files checker failed to reject {entry_name}",
                )

    def test_shipping_out_prod_checker_rejects_devroot_and_su(self) -> None:
        self.assertTrue(CHECK_SHIPPING_PY.is_file(), f"Missing {CHECK_SHIPPING_PY}")

        with tempfile.TemporaryDirectory(prefix="qiv_ship_out_") as td:
            out_prod = pathlib.Path(td) / "qivplayer"
            (out_prod / "system" / "system_ext" / "etc" / "selinux").mkdir(parents=True)
            (out_prod / "system" / "system_ext" / "etc" / "selinux" / "system_ext_sepolicy.cil").write_text(
                "(typeattribute clean_attr)\n", encoding="utf-8"
            )
            res_ok = subprocess.run(
                [sys.executable, str(CHECK_SHIPPING_PY), "--out-prod", str(out_prod)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res_ok.returncode, 0, res_ok.stderr + res_ok.stdout)

            (out_prod / "system" / "system_ext" / "etc" / "selinux" / "system_ext_sepolicy.cil").write_text(
                "(type qiv_dev_root_provision)\n", encoding="utf-8"
            )
            res_bad = subprocess.run(
                [sys.executable, str(CHECK_SHIPPING_PY), "--out-prod", str(out_prod)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(res_bad.returncode, 0)

    def test_build_aosp16_invokes_shipping_checker_and_stages_kernel(self) -> None:
        text = BUILD_AOSP_SH.read_text(encoding="utf-8")
        self.assertIn("check_shipping_target_files.py", text)
        self.assertIn('cp -f "${REAL_KERNEL_DIR}/bzImage" "${STAGE_DIR}/bzImage"', text)
        self.assertIn('cp -f "${REAL_KERNEL_DIR}/kernel.config" "${STAGE_DIR}/kernel.config"', text)

    @unittest.skipUnless(os.name == "nt", "PowerShell key generator tests run on Windows")
    def test_keygen_script_rejects_in_repo_path_and_generates_21_files_outside(self) -> None:
        self.assertTrue(KEYGEN_PS1.is_file(), f"Missing {KEYGEN_PS1}")

        # Must refuse in-repo path (including relative traversal into repo).
        for bad_target in (str(REPO_ROOT / "tools" / "bad_keys"), ".\\bad_keys_in_repo"):
            proc = subprocess.run(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(KEYGEN_PS1),
                    "-OutDir",
                    bad_target,
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0, f"Keygen must refuse in-repo target {bad_target}")
            self.assertFalse((REPO_ROOT / "bad_keys_in_repo").exists())

        with tempfile.TemporaryDirectory(prefix="qiv_test_d8_keys_") as td:
            out_dir = pathlib.Path(td) / "keys"
            proc = subprocess.run(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(KEYGEN_PS1),
                    "-OutDir",
                    str(out_dir),
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
            self.assertNotIn("PRIVATE KEY", proc.stdout)
            self.assertNotIn("PRIVATE KEY", proc.stderr)
            expected_stems = (
                "releasekey",
                "platform",
                "shared",
                "media",
                "networkstack",
                "sdk_sandbox",
                "bluetooth",
                "nfc",
                "cts_uicc_2021",
                "apex_container",
            )
            for stem in expected_stems:
                self.assertTrue((out_dir / f"{stem}.pk8").is_file(), f"Missing {stem}.pk8")
                self.assertGreater((out_dir / f"{stem}.pk8").stat().st_size, 0)
                self.assertTrue((out_dir / f"{stem}.x509.pem").is_file(), f"Missing {stem}.x509.pem")
                self.assertIn(stem, proc.stdout)
            self.assertTrue((out_dir / "apex_payload.pem").is_file(), "Missing apex_payload.pem")
            self.assertGreater((out_dir / "apex_payload.pem").stat().st_size, 0)
            # Regression: generated keys must have valid file-level NTFS ACLs readable in both
            # Windows and WSL2 (not empty DACLs from icacls /T with directory-only (OI)(CI) flags).
            self.assertIn("BEGIN CERTIFICATE", (out_dir / "releasekey.x509.pem").read_text(encoding="ascii"))
            wsl_path = subprocess.run(
                ["wsl.exe", "-d", "Ubuntu", "--exec", "wslpath", "-u", str(out_dir / "releasekey.x509.pem").replace("\\", "/")],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(wsl_path.returncode, 0, wsl_path.stderr)
            wsl_read = subprocess.run(
                ["wsl.exe", "-d", "Ubuntu", "--exec", "head", "-c", "27", wsl_path.stdout.strip()],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(wsl_read.returncode, 0, wsl_read.stderr)
            self.assertIn("BEGIN CERTIFICATE", wsl_read.stdout)


if __name__ == "__main__":
    unittest.main()
