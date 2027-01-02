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

    def test_shipping_checkers_catch_mixed_case_magisk_and_nested_out_prod_leaks(self) -> None:
        with tempfile.TemporaryDirectory(prefix="qiv_ship_case_") as td:
            root = pathlib.Path(td)
            for idx, (entry, body) in enumerate(
                (
                    ("SYSTEM/app/qivtestapk/qivtestapk.apk", b"apk"),
                    ("SYSTEM/app/Magisk/magisk.apk", b"apk"),
                    ("SYSTEM/system_ext/etc/selinux/system_ext_sepolicy.cil", b"(type QIVROOT_STATUS_FILE)\n"),
                )
            ):
                bad_zip = root / f"case-{idx}.zip"
                with zipfile.ZipFile(bad_zip, "w") as zf:
                    zf.writestr("SYSTEM/priv-app/Settings/Settings.apk", b"ok")
                    zf.writestr(entry, body)
                res = subprocess.run(
                    [sys.executable, str(CHECK_SHIPPING_PY), "--target-files", str(bad_zip)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(res.returncode, 0, f"target_files checker missed {entry}")

            # Nested unknown directory under OUT_PROD containing magisk or lowercase test APK must be caught.
            out_prod = root / "out_prod"
            nested = out_prod / "system" / "priv-app" / "NestedTool"
            nested.mkdir(parents=True)
            (nested / "MagiskHelper.apk").write_bytes(b"apk")
            res_out = subprocess.run(
                [sys.executable, str(CHECK_SHIPPING_PY), "--out-prod", str(out_prod)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(res_out.returncode, 0, "out_prod checker missed nested MagiskHelper.apk")

    def test_run_hw_nightly_hardened_utf8_python_redirect_and_counts(self) -> None:
        nightly_ps1 = TOOLS_DIR / "run_hw_nightly.ps1"
        text = nightly_ps1.read_text(encoding="utf-8")
        self.assertIn("$rc = -1", text)
        self.assertIn("with open(sys.argv[1],'wb') as f:", text)
        self.assertIn("Get-Content -Raw -Encoding UTF8 -LiteralPath $filterOut", text)
        self.assertIn("Add-Content -Encoding UTF8 -LiteralPath $log -Value $chunk", text)

        m = re.search(r"\$filters\s*=\s*@\((.*?)\n\s*\)", text, re.DOTALL)
        self.assertIsNotNone(m, "$filters array missing in run_hw_nightly.ps1")
        group_counts = [
            (int(fc), int(tc))
            for fc, tc in re.findall(r"\((\d+)\s+filters?\s*->\s*(\d+)\s+tests?\)", m.group(1))
        ]
        self.assertEqual(sum(fc for fc, _ in group_counts), 66)
        self.assertEqual(sum(tc for _, tc in group_counts), 141)

    def test_phase2_and_phase4_use_dynamic_adb_port_without_global_kill_server(self) -> None:
        p2 = (REPO_ROOT / "host" / "tests" / "test_phase2_io_and_adb.cpp").read_text(encoding="utf-8")
        p4 = (REPO_ROOT / "host" / "tests" / "test_phase4_aosp_boot.cpp").read_text(encoding="utf-8")
        self.assertNotIn("kill-server", p2, "Phase 2 test must use ephemeral ADB port instead of global adb kill-server")
        self.assertNotIn("kill-server", p4, "Phase 4 test must use dynamic ADB port instead of global adb kill-server")

    @unittest.skipUnless(os.name == "nt", "PowerShell key generator tests run on Windows")
    def test_keygen_script_rejects_malformed_subject_dn(self) -> None:
        with tempfile.TemporaryDirectory(prefix="qiv_test_d8_subj_") as td:
            out_dir = pathlib.Path(td) / "keys"
            for bad_subj in ("//", "/C=US/", "/C=US//O=QivPlayer", "/NotAnRdn"):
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
                        "-Subject",
                        bad_subj,
                        "-WslDistro",
                        "__QivNonexistentDistro__",
                    ],
                    cwd=str(REPO_ROOT),
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(proc.returncode, 0, f"Keygen must reject malformed Subject {bad_subj!r}")
                self.assertIn("Invalid X.509 Subject DN", proc.stderr + proc.stdout)
                self.assertFalse(out_dir.exists())

    def test_build_aosp16_invokes_shipping_checker_and_stages_kernel(self) -> None:
        text = BUILD_AOSP_SH.read_text(encoding="utf-8")
        self.assertIn("check_shipping_target_files.py", text)
        self.assertIn('cp -f "${REAL_KERNEL_DIR}/bzImage" "${STAGE_DIR}/bzImage"', text)
        self.assertIn('cp -f "${REAL_KERNEL_DIR}/kernel.config" "${STAGE_DIR}/kernel.config"', text)

    def test_build_aosp16_shipping_clean_userdata_extracts_from_signed_zip_with_trap(self) -> None:
        text = BUILD_AOSP_SH.read_text(encoding="utf-8")
        marker = 'if [[ "${QIV_EXPORT_CLEAN_USERDATA:-0}" == "1" ]]; then'
        start = text.find(marker)
        self.assertNotEqual(start, -1, "Shipping QIV_EXPORT_CLEAN_USERDATA block missing in build_aosp16.sh")
        end = text.find("Shipping signing complete", start)
        self.assertNotEqual(end, -1, "Shipping completion banner missing after QIV_EXPORT_CLEAN_USERDATA block")
        block = text[start:end]
        self.assertNotIn(
            'cp -f "${STAGE_DIR}/userdata.ext4.img"',
            block,
            "Shipping clean-userdata export must never copy potentially-booted STAGE_DIR/userdata.ext4.img",
        )
        self.assertIn(
            "${SIGNED_IMG_HOST}",
            block,
            "Shipping clean-userdata export must extract clean userdata.img directly from SIGNED_IMG_HOST",
        )
        self.assertIn(
            "trap 'rm -rf \"${SHIP_UD_TMP}\"' EXIT",
            block,
            "Shipping clean-userdata export must clean up SHIP_UD_TMP via an EXIT trap",
        )

    @unittest.skipUnless(os.name == "nt", "PowerShell key generator tests run on Windows")
    def test_keygen_script_purges_preexisting_explicit_aces_and_enforces_sid_owner_only(self) -> None:
        self.assertTrue(KEYGEN_PS1.is_file(), f"Missing {KEYGEN_PS1}")

        with tempfile.TemporaryDirectory(prefix="qiv_test_d8_acl_") as td:
            out_dir = pathlib.Path(td) / "preexisting_keys"
            out_dir.mkdir()
            # Pre-seed an explicit non-owner ACE (BUILTIN\Users, S-1-5-32-545) on the existing directory.
            grant = subprocess.run(
                ["icacls.exe", str(out_dir), "/grant", "*S-1-5-32-545:(OI)(CI)RX"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(grant.returncode, 0, grant.stderr + grant.stdout)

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

            inspect_ps = (
                "$ownerSid = [System.Security.Principal.WindowsIdentity]::GetCurrent().User.Value;"
                "Write-Output ('OWNER=' + $ownerSid);"
                "$root = $env:QIV_ACL_INSPECT_DIR;"
                "$targets = @($root, (Join-Path $root 'releasekey.pk8'), (Join-Path $root 'releasekey.x509.pem'));"
                "foreach ($t in $targets) {"
                "  if ([System.IO.Directory]::Exists($t)) {"
                "    $acl = [System.IO.Directory]::GetAccessControl($t, [System.Security.AccessControl.AccessControlSections]::Access)"
                "  } else {"
                "    $acl = [System.IO.File]::GetAccessControl($t, [System.Security.AccessControl.AccessControlSections]::Access)"
                "  }"
                "  $sids = @($acl.GetAccessRules($true, $true, [System.Security.Principal.SecurityIdentifier]) | ForEach-Object { $_.IdentityReference.Value + ':' + $_.AccessControlType + ':' + $_.IsInherited });"
                "  Write-Output ('TARGET=' + $t + '|PROTECTED=' + $acl.AreAccessRulesProtected + '|ACES=' + ($sids -join ','))"
                "}"
            )
            inspect_env = os.environ.copy()
            inspect_env["QIV_ACL_INSPECT_DIR"] = str(out_dir)
            chk = subprocess.run(
                ["powershell.exe", "-NoProfile", "-Command", inspect_ps],
                env=inspect_env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(chk.returncode, 0, chk.stderr + chk.stdout)
            lines = [ln.strip() for ln in chk.stdout.splitlines() if ln.strip()]
            owner_sid = next(ln.split("=", 1)[1] for ln in lines if ln.startswith("OWNER="))
            allowed_sids = {"S-1-5-18", owner_sid}
            target_lines = [ln for ln in lines if ln.startswith("TARGET=")]
            self.assertEqual(len(target_lines), 3, chk.stdout)
            for tl in target_lines:
                self.assertIn("|PROTECTED=True|", tl, f"ACL inheritance not disabled: {tl}")
                aces_part = tl.split("|ACES=", 1)[1]
                entries = [e for e in aces_part.split(",") if e]
                seen_sids = set()
                for entry in entries:
                    sid, access_type, inherited = entry.split(":")
                    self.assertEqual(access_type, "Allow", f"Unexpected ACE type in {tl}")
                    self.assertEqual(inherited, "False", f"Unexpected inherited ACE in {tl}")
                    self.assertIn(sid, allowed_sids, f"Disallowed principal SID {sid} remained in ACL: {tl}")
                    seen_sids.add(sid)
                self.assertEqual(seen_sids, allowed_sids, f"Expected strictly SYSTEM + owner SIDs in {tl}")

    @unittest.skipUnless(os.name == "nt", "PowerShell key generator tests run on Windows")
    def test_keygen_script_rejects_unc_subst_and_junction_repo_aliases(self) -> None:
        self.assertTrue(KEYGEN_PS1.is_file(), f"Missing {KEYGEN_PS1}")

        # 1. UNC / admin-share alias pointing into repo must be refused immediately.
        drive_letter = REPO_ROOT.drive.rstrip(":")
        rest = str(REPO_ROOT).split(":", 1)[1].lstrip("\\/")
        unc_alias = f"\\\\localhost\\{drive_letter}$\\{rest}\\_qiv_bad_unc_keys"
        unc_probe = REPO_ROOT / "_qiv_bad_unc_keys"
        try:
            unc_proc = subprocess.run(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(KEYGEN_PS1),
                    "-OutDir",
                    unc_alias,
                    "-WslDistro",
                    "__QivNonexistentDistro__",
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(unc_proc.returncode, 0)
            self.assertIn("Refusing", unc_proc.stderr + unc_proc.stdout)
            self.assertFalse(unc_probe.exists())
        finally:
            if unc_probe.exists():
                unc_probe.rmdir()

        # 2. External NTFS directory junction pointing into repo must be refused before creating anything.
        with tempfile.TemporaryDirectory(prefix="qiv_test_d8_junc_") as td:
            junc_path = pathlib.Path(td) / "repo_tools_junc"
            mk = subprocess.run(
                ["cmd.exe", "/c", "mklink", "/J", str(junc_path), str(REPO_ROOT / "tools")],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(mk.returncode, 0, mk.stderr + mk.stdout)
            junc_target = junc_path / "_qiv_bad_junc_keys"
            junc_proc = subprocess.run(
                [
                    "powershell.exe",
                    "-NoProfile",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-File",
                    str(KEYGEN_PS1),
                    "-OutDir",
                    str(junc_target),
                    "-WslDistro",
                    "__QivNonexistentDistro__",
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(junc_proc.returncode, 0)
            self.assertIn("Refusing", junc_proc.stderr + junc_proc.stdout)
            self.assertFalse((REPO_ROOT / "tools" / "_qiv_bad_junc_keys").exists())

        # 3. subst drive mapped to repo root must be canonicalized and refused before creating anything.
        free_letter = None
        for ch in "ZYXWVUTSRQPONMLK":
            if not pathlib.Path(f"{ch}:\\").exists():
                free_letter = ch
                break
        if free_letter is not None:
            subst_probe = REPO_ROOT / "_qiv_bad_subst_keys"
            mk_subst = subprocess.run(
                ["subst.exe", f"{free_letter}:", str(REPO_ROOT)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(mk_subst.returncode, 0, mk_subst.stderr + mk_subst.stdout)
            try:
                subst_proc = subprocess.run(
                    [
                        "powershell.exe",
                        "-NoProfile",
                        "-ExecutionPolicy",
                        "Bypass",
                        "-File",
                        str(KEYGEN_PS1),
                        "-OutDir",
                        f"{free_letter}:\\_qiv_bad_subst_keys",
                        "-WslDistro",
                        "__QivNonexistentDistro__",
                    ],
                    cwd=str(REPO_ROOT),
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(subst_proc.returncode, 0)
                self.assertIn("Refusing", subst_proc.stderr + subst_proc.stdout)
                self.assertFalse(subst_probe.exists(), "Keygen must refuse subst alias before creating directory")
            finally:
                subprocess.run(["subst.exe", f"{free_letter}:", "/D"], capture_output=True, check=False)
                if subst_probe.exists():
                    subst_probe.rmdir()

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
