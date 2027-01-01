#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Verify that a QivPlayer shipping AOSP build (`OUT_PROD` and/or `target_files.zip`)
contains zero debug/test APKs, zero `su` binaries, and zero `QivRoot`/developer-root artifacts
or SELinux types.
"""

from __future__ import annotations

import argparse
import pathlib
import sys
import zipfile

FORBIDDEN_PATH_TOKENS = (
    "QivRoot",
    "qiv_dev_root_provision",
    "init.qivplayer.devroot.rc",
    "preinstalled-packages-qivroot.xml",
    "QivTestApk",
    "QivVkTestApk",
    "QivArm64GameApk",
    "QivVk3DTestApk",
    "QivGles32TestApk",
    "QivPageSizeArm64Apk",
    "QivGnssTestApk",
    "QivHalProbeApk",
    "QivVideoTestApk",
    "QivRootProbe",
    "libqiv_ps_",
)

FORBIDDEN_EXACT_SUFFIXES = (
    "/bin/su",
    "/xbin/su",
)

FORBIDDEN_SEPOLICY_TOKENS = (
    "qivroot_status_file",
    "qiv_dev_root_provision",
)

SEPOLICY_TARGET_FILES_SUFFIXES = (
    "system_ext_sepolicy.cil",
    "system_ext_file_contexts",
)


def _is_forbidden_path(rel_posix: str) -> str | None:
    norm = "/" + rel_posix.lstrip("/")
    for token in FORBIDDEN_PATH_TOKENS:
        if token in norm:
            return f"forbidden shipping artifact token '{token}' in '{rel_posix}'"
    for suffix in FORBIDDEN_EXACT_SUFFIXES:
        if norm.endswith(suffix):
            return f"forbidden su binary '{rel_posix}'"
    return None


def check_target_files_zip(zip_path: pathlib.Path) -> list[str]:
    if not zip_path.is_file():
        return [f"target_files zip does not exist: {zip_path}"]
    violations: list[str] = []
    with zipfile.ZipFile(zip_path, "r") as zf:
        for entry in zf.namelist():
            reason = _is_forbidden_path(entry)
            if reason is not None:
                violations.append(reason)
            if entry.endswith(SEPOLICY_TARGET_FILES_SUFFIXES):
                body = zf.read(entry).decode("utf-8", errors="replace")
                for tok in FORBIDDEN_SEPOLICY_TOKENS:
                    if tok in body:
                        violations.append(
                            f"forbidden devroot SELinux token '{tok}' in '{entry}'"
                        )
    return violations


def check_out_prod_dir(out_prod: pathlib.Path) -> list[str]:
    if not out_prod.is_dir():
        return [f"out_prod directory does not exist: {out_prod}"]
    violations: list[str] = []

    direct_paths = (
        "system/xbin/su",
        "system/bin/su",
        "system/product/app/QivRoot",
        "product/app/QivRoot",
        "system/system_ext/bin/qiv_dev_root_provision.sh",
        "system_ext/bin/qiv_dev_root_provision.sh",
        "system/system_ext/etc/init/init.qivplayer.devroot.rc",
        "system_ext/etc/init/init.qivplayer.devroot.rc",
        "system/product/etc/sysconfig/preinstalled-packages-qivroot.xml",
        "product/etc/sysconfig/preinstalled-packages-qivroot.xml",
        "system/app/QivTestApk",
        "system/app/QivVkTestApk",
        "system/app/QivArm64GameApk",
        "system/app/QivVk3DTestApk",
        "system/app/QivGles32TestApk",
        "system/app/QivPageSizeArm64Apk",
        "system/app/QivGnssTestApk",
        "system/app/QivHalProbeApk",
        "system/app/QivVideoTestApk",
    )
    for rel in direct_paths:
        if (out_prod / rel).exists():
            violations.append(f"forbidden shipping output exists: {rel}")

    for lib_dir in ("system/lib64", "system/lib64/arm64"):
        d = out_prod / lib_dir
        if d.is_dir():
            for match in sorted(d.glob("libqiv_ps_*.so")):
                violations.append(
                    f"forbidden debug page-size library exists: {match.relative_to(out_prod).as_posix()}"
                )

    sepolicy_paths = (
        "system/system_ext/etc/selinux/system_ext_sepolicy.cil",
        "system_ext/etc/selinux/system_ext_sepolicy.cil",
        "system/system_ext/etc/selinux/system_ext_file_contexts",
        "system_ext/etc/selinux/system_ext_file_contexts",
    )
    for rel in sepolicy_paths:
        p = out_prod / rel
        if p.is_file():
            body = p.read_text(encoding="utf-8", errors="replace")
            for tok in FORBIDDEN_SEPOLICY_TOKENS:
                if tok in body:
                    violations.append(f"forbidden devroot SELinux token '{tok}' in '{rel}'")

    return violations


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Verify shipping AOSP build outputs contain zero dev/test/root artifacts."
    )
    parser.add_argument("--out-prod", type=pathlib.Path, default=None)
    parser.add_argument("--target-files", type=pathlib.Path, default=None)
    args = parser.parse_args(argv)

    if args.out_prod is None and args.target_files is None:
        print("ERROR: specify --out-prod and/or --target-files", file=sys.stderr)
        return 2

    violations: list[str] = []
    if args.out_prod is not None:
        violations.extend(check_out_prod_dir(args.out_prod))
    if args.target_files is not None:
        violations.extend(check_target_files_zip(args.target_files))

    if violations:
        print("[check_shipping_target_files] FAILED:", file=sys.stderr)
        for v in violations:
            print(f"  - {v}", file=sys.stderr)
        return 1

    print("[check_shipping_target_files] PASSED (zero debug/test/su/QivRoot leaks).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
