#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""QivPlayer repository hygiene, SPDX license boundary, and security invariant checks."""

from __future__ import annotations

import pathlib
import re
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent

DUAL_SPDX = "SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only"
GPL2_SPDX = "SPDX-License-Identifier: GPL-2.0-only"
HOST_SPDX = "SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0"

LF_ONLY_GLOBS = [
    "guest/kernel/scripts/*.sh",
    "guest/kernel/patches/*.patch",
    "guest/kernel/configs/*.fragment",
    "guest/kernel/drivers/qiv/Kconfig",
    "guest/kernel/drivers/qiv/Makefile",
    "guest/initramfs/*.sh",
    "guest/tests/*.sh",
    "guest/tests/initramfs/*.sh",
    "guest/tests/initramfs/init",
    "guest/android/device/qiv/qivplayer/*.sh",
    "guest/android/device/qiv/qivplayer/devroot/*.sh",
    "guest/android/patches/adbd/*.sh",
    "guest/android/patches/audio/*.sh",
    "guest/android/patches/camera/*.sh",
    "guest/android/patches/digitalis/*.sh",
    "guest/android/patches/framework/*.sh",
    "tools/*.sh",
]


def first_lines(path: pathlib.Path, count: int = 5) -> str:
    with path.open("r", encoding="utf-8", errors="replace") as f:
        return "".join(f.readline() for _ in range(count))


def check_spdx(errors: list[str]) -> int:
    checked = 0

    for p in sorted((REPO_ROOT / "common" / "include" / "qiv" / "abi").glob("*.h")):
        checked += 1
        if DUAL_SPDX not in first_lines(p):
            errors.append(f"SPDX mismatch in {p.relative_to(REPO_ROOT)}: expected '{DUAL_SPDX}'")

    for p in sorted((REPO_ROOT / "guest" / "kernel" / "drivers" / "qiv").iterdir()):
        if p.is_file():
            checked += 1
            if GPL2_SPDX not in first_lines(p):
                errors.append(f"SPDX mismatch in {p.relative_to(REPO_ROOT)}: expected '{GPL2_SPDX}'")

    for sub in ("app", "devices", "gfx", "input", "shell", "vmm"):
        d = REPO_ROOT / "host" / sub
        if not d.exists():
            continue
        for p in sorted(d.rglob("*")):
            if p.suffix in {".hpp", ".cpp", ".h", ".c"}:
                checked += 1
                if HOST_SPDX not in first_lines(p):
                    errors.append(f"SPDX mismatch in {p.relative_to(REPO_ROOT)}: expected '{HOST_SPDX}'")

    return checked


def check_adb_loopback_security(errors: list[str]) -> None:
    adb_cpp = REPO_ROOT / "host" / "devices" / "qiv_adb.cpp"
    text = adb_cpp.read_text(encoding="utf-8")
    if "INADDR_LOOPBACK" not in text:
        errors.append("host/devices/qiv_adb.cpp must bind strictly to INADDR_LOOPBACK (127.0.0.1)")
    # Strip comments before checking forbidden wildcard bind tokens.
    no_comments = re.sub(r"//.*", "", text)
    no_comments = re.sub(r"/\*.*?\*/", "", no_comments, flags=re.S)
    for forbidden in ("INADDR_ANY", "in6addr_any", "0.0.0.0"):
        if forbidden in no_comments:
            errors.append(
                f"Security violation in host/devices/qiv_adb.cpp: forbidden wildcard bind token '{forbidden}'"
            )


def check_lf_line_endings(errors: list[str]) -> int:
    checked = 0
    for pattern in LF_ONLY_GLOBS:
        for p in sorted(REPO_ROOT.glob(pattern)):
            if not p.is_file():
                continue
            checked += 1
            if b"\r\n" in p.read_bytes():
                errors.append(f"CRLF detected in Linux/WSL2 file: {p.relative_to(REPO_ROOT)}")
    return checked


def check_fuzz_corpus(errors: list[str]) -> int:
    corpus_root = REPO_ROOT / "guest" / "tests" / "fuzz_corpus" / "vk_wire"
    if not corpus_root.exists():
        return 0
    max_file_bytes = 256 * 1024
    max_seeds_total_bytes = 8 * 1024 * 1024
    checked = 0
    seeds_total = 0
    for sub in ("seeds", "regressions"):
        d = corpus_root / sub
        if not d.exists():
            continue
        for p in sorted(d.iterdir()):
            if not p.is_file() or p.name == ".gitkeep":
                continue
            checked += 1
            sz = p.stat().st_size
            if sz > max_file_bytes:
                errors.append(
                    f"Fuzz corpus file exceeds 256 KiB ({sz} B): {p.relative_to(REPO_ROOT)}"
                )
            if sub == "seeds":
                seeds_total += sz
    if seeds_total > max_seeds_total_bytes:
        errors.append(
            f"Fuzz seeds directory exceeds 8 MiB ({seeds_total} B): "
            f"{(corpus_root / 'seeds').relative_to(REPO_ROOT)}"
        )
    return checked


def main() -> int:
    errors: list[str] = []
    spdx_count = check_spdx(errors)
    check_adb_loopback_security(errors)
    lf_count = check_lf_line_endings(errors)
    corpus_count = check_fuzz_corpus(errors)

    if errors:
        print("[QivPlayer Hygiene] FAILED:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    print(
        f"[QivPlayer Hygiene] PASSED "
        f"(spdx_files={spdx_count}, lf_files={lf_count}, "
        f"fuzz_corpus_files={corpus_count}, adb_loopback_verified=1)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
