#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Verify that a QivPlayer shipping AOSP build (`OUT_PROD` and/or `target_files.zip`)
contains zero debug/test APKs, zero `su` binaries, and zero `QivRoot`/developer-root artifacts
or SELinux types.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import sys
import zipfile

FORBIDDEN_PATH_TOKENS = (
    "qivroot",
    "qiv_dev_root_provision",
    "init.qivplayer.devroot.rc",
    "preinstalled-packages-qivroot.xml",
    "qivtestapk",
    "qivvktestapk",
    "qivarm64gameapk",
    "qivvk3dtestapk",
    "qivgles32testapk",
    "qivpagesizearm64apk",
    "qivgnsstestapk",
    "qivhalprobeapk",
    "qivvideotestapk",
    "qivrootprobe",
    "libqiv_ps_",
    "magisk",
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
    norm = "/" + rel_posix.lstrip("/").lower()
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
            if entry.lower().endswith(SEPOLICY_TARGET_FILES_SUFFIXES):
                body = zf.read(entry).decode("utf-8", errors="replace").lower()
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

    partition_roots = ("system", "vendor", "product", "system_ext")
    for part in partition_roots:
        part_dir = out_prod / part
        if not part_dir.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(part_dir, followlinks=False):
            dirnames.sort()
            filenames.sort()
            cur = pathlib.Path(dirpath)
            for name in (*dirnames, *filenames):
                full = cur / name
                rel_posix = full.relative_to(out_prod).as_posix()
                reason = _is_forbidden_path(rel_posix)
                if reason is not None:
                    violations.append(reason)
                if (
                    name.lower().endswith(SEPOLICY_TARGET_FILES_SUFFIXES)
                    and full.is_file()
                    and not full.is_symlink()
                ):
                    body = full.read_text(encoding="utf-8", errors="replace").lower()
                    for tok in FORBIDDEN_SEPOLICY_TOKENS:
                        if tok in body:
                            violations.append(
                                f"forbidden devroot SELinux token '{tok}' in '{rel_posix}'"
                            )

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
