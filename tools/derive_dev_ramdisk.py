#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Deterministic developer ramdisk derivation for Magisk v31.1 (Phase 7B.8 G0).

Verifies the pinned upstream Magisk v31.1 APK by exact size and SHA-256, rejects
already-patched ramdisks and protected output paths, preserves fstab.qivplayer
byte-for-byte, normalizes SVR4 newc CPIO + gzip output (mtime=0, sorted entries,
CRC32 XZ payloads), proves byte-identical reproducibility across two independent
temp derivations, enforces linux_boot_loader.cpp initramfs bounds with 64 KiB
ADB overlay headroom, and emits a sanitized provenance JSON manifest.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import gzip
import hashlib
import io
import json
import lzma
import os
import pathlib
import re
import stat
import sys
import tempfile
import zipfile

PINNED_MAGISK_VERSION = "31.1"
PINNED_MAGISK_VERSION_CODE = 31100
PINNED_MAGISK_SIZE = 10_679_283
PINNED_MAGISK_SHA256 = "89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7"
PINNED_MAGISK_SIGNER_SHA256 = "b4cb83b4dad99f997dbe872f013aa16c14eec41d167021f371f7e1330f273ee6"

INITRAMFS_BASE_GPA = 64 * 1024 * 1024
LOW_RAM_CEILING_GPA = 3 * 1024 * 1024 * 1024
DEFAULT_COMMITTED_RAM_BYTES = 1024 * 1024 * 1024
ADB_OVERLAY_HEADROOM_BYTES = 65_536

MAX_APK_ENTRIES = 512
MAX_RAMDISK_UNCOMPRESSED_BYTES = 256 * 1024 * 1024
REQUIRED_V311_ENTRIES = (
    "lib/x86_64/libmagiskinit.so",
    "lib/x86_64/libmagisk.so",
    "lib/x86_64/libinit-ld.so",
    "lib/x86_64/libmagiskboot.so",
)
PREINIT_DEVICE_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")


class DerivationError(ValueError):
    """Raised when ramdisk derivation fails closed."""


@dataclass(frozen=True)
class CpioEntry:
    name: str
    mode: int
    uid: int
    gid: int
    nlink: int
    mtime: int
    devmajor: int
    devminor: int
    rdevmajor: int
    rdevminor: int
    data: bytes


def _align4(value: int) -> int:
    return (value + 3) & ~3


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _normalize_posix_path(path: pathlib.Path) -> str:
    resolved = os.path.realpath(os.fspath(path))
    return resolved.replace("\\", "/").casefold()


def check_safe_output_path(path: pathlib.Path, label: str) -> None:
    norm = _normalize_posix_path(path)
    if norm in ("", "/") or re.fullmatch(r"[a-z]:/?", norm):
        raise DerivationError(f"Refusing root {label} path")
    for marker, reason in (
        ("/stage/aosp16", "protected stock stage"),
        ("/stage/aosp16-7b8-stock", "protected stock stage"),
        ("/qivroot", "protected QivRoot repository"),
    ):
        if marker in norm:
            tail = norm.split(marker, 1)[1]
            if tail == "" or tail.startswith("/"):
                raise DerivationError(f"Refusing {reason} {label} path")
    if "/instances/" in norm or norm.endswith("/instances"):
        raise DerivationError(f"Refusing live instances {label} path")


def check_initramfs_size_bound(
    derived_size_bytes: int,
    committed_ram_bytes: int = DEFAULT_COMMITTED_RAM_BYTES,
    headroom_bytes: int = ADB_OVERLAY_HEADROOM_BYTES,
) -> int:
    if derived_size_bytes <= 0:
        raise DerivationError("Derived ramdisk is empty")
    if committed_ram_bytes <= INITRAMFS_BASE_GPA:
        raise DerivationError("Committed RAM must exceed 64 MiB initramfs base")
    max_initramfs_bytes = min(committed_ram_bytes, LOW_RAM_CEILING_GPA) - INITRAMFS_BASE_GPA
    max_initramfs_bytes = min(max_initramfs_bytes, 0xFFFF_FFFF)
    total_with_headroom = derived_size_bytes + headroom_bytes
    if total_with_headroom > max_initramfs_bytes:
        raise DerivationError(
            f"Derived ramdisk ({derived_size_bytes} B) + headroom ({headroom_bytes} B) "
            f"exceeds initramfs bound ({max_initramfs_bytes} B)"
        )
    return max_initramfs_bytes


def validate_preinit_device(preinit_device: str | None) -> str | None:
    if preinit_device is None:
        return None
    if not PREINIT_DEVICE_RE.fullmatch(preinit_device) or ".." in preinit_device:
        raise DerivationError("Invalid --preinit-device token")
    return preinit_device


def parse_newc_cpio(raw: bytes) -> list[CpioEntry]:
    entries: list[CpioEntry] = []
    pos = 0
    total = len(raw)
    if total > MAX_RAMDISK_UNCOMPRESSED_BYTES:
        raise DerivationError("Uncompressed ramdisk exceeds safety limit")
    while pos < total:
        # Skip zero-padding bytes between concatenated CPIO archives.
        if total - pos < 6:
            if all(b == 0 for b in raw[pos:]):
                break
            raise DerivationError("Truncated CPIO stream")
        magic = raw[pos : pos + 6]
        if magic == b"\x00\x00\x00\x00\x00\x00":
            while pos < total and raw[pos] == 0:
                pos += 1
            continue
        if magic not in (b"070701", b"070702"):
            raise DerivationError(f"Unsupported CPIO magic at offset {pos}")
        if total - pos < 110:
            raise DerivationError(f"Truncated CPIO header at offset {pos}")
        hdr = raw[pos : pos + 110].decode("ascii")
        fields = [int(hdr[6 + i * 8 : 14 + i * 8], 16) for i in range(13)]
        (
            _ino,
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
            _check,
        ) = fields
        pos += 110
        if namesize == 0 or pos + namesize > total:
            raise DerivationError("Invalid CPIO entry name length")
        name_raw = raw[pos : pos + namesize]
        if not name_raw.endswith(b"\x00"):
            raise DerivationError("CPIO entry name missing NUL terminator")
        name = name_raw[:-1].decode("utf-8")
        pos = _align4(pos + namesize)
        if pos + filesize > total:
            raise DerivationError(f"Truncated CPIO entry payload for '{name}'")
        data = raw[pos : pos + filesize]
        pos = _align4(pos + filesize)
        if name == "TRAILER!!!":
            continue
        # Normalize leading "./" away consistently.
        while name.startswith("./"):
            name = name[2:]
        if name in ("", "."):
            continue
        if name.startswith("/") or ".." in name.split("/") or "\\" in name:
            raise DerivationError(f"Unsafe CPIO entry path: '{name}'")
        entries.append(
            CpioEntry(
                name=name,
                mode=mode,
                uid=uid,
                gid=gid,
                nlink=nlink,
                mtime=mtime,
                devmajor=devmajor,
                devminor=devminor,
                rdevmajor=rdevmajor,
                rdevminor=rdevminor,
                data=data,
            )
        )
    return entries


def build_newc_cpio(entries: list[CpioEntry]) -> bytes:
    sorted_entries = sorted(entries, key=lambda e: e.name.encode("utf-8"))
    out = bytearray()

    def _emit(e: CpioEntry, ino: int) -> None:
        name_bytes = e.name.encode("utf-8") + b"\x00"
        hdr = (
            "070701"
            f"{ino:08x}"
            f"{e.mode:08x}"
            f"{e.uid:08x}"
            f"{e.gid:08x}"
            f"{e.nlink:08x}"
            f"{0:08x}"
            f"{len(e.data):08x}"
            f"{e.devmajor:08x}"
            f"{e.devminor:08x}"
            f"{e.rdevmajor:08x}"
            f"{e.rdevminor:08x}"
            f"{len(name_bytes):08x}"
            f"{0:08x}"
        ).encode("ascii")
        out.extend(hdr)
        out.extend(name_bytes)
        while len(out) % 4 != 0:
            out.append(0)
        out.extend(e.data)
        while len(out) % 4 != 0:
            out.append(0)

    for idx, entry in enumerate(sorted_entries, start=1):
        _emit(entry, idx)
    trailer = CpioEntry(
        name="TRAILER!!!",
        mode=0,
        uid=0,
        gid=0,
        nlink=1,
        mtime=0,
        devmajor=0,
        devminor=0,
        rdevmajor=0,
        rdevminor=0,
        data=b"",
    )
    _emit(trailer, 0)
    return bytes(out)


def _gzip_deterministic(raw: bytes) -> bytes:
    buf = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=buf, compresslevel=9, mtime=0) as gz:
        gz.write(raw)
    return buf.getvalue()


def _xz_crc32(raw: bytes) -> bytes:
    return lzma.compress(raw, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, preset=6)


def _check_not_already_patched(entries: list[CpioEntry]) -> None:
    for entry in entries:
        parts = entry.name.split("/")
        base_cf = parts[-1].casefold()
        if (
            parts[0] == ".backup"
            or parts[0] == "overlay.d"
            or "magisk" in base_cf
            or base_cf == ".magisk"
        ):
            raise DerivationError(f"Pristine ramdisk already contains Magisk marker '{entry.name}'")


def _read_regular_file_bytes(path: pathlib.Path, label: str, max_bytes: int) -> bytes:
    try:
        st = path.lstat()
    except OSError as exc:
        raise DerivationError(f"Unable to stat {label}") from exc
    if not stat.S_ISREG(st.st_mode):
        raise DerivationError(f"{label} must be a regular non-symlink file")
    if st.st_size <= 0 or st.st_size > max_bytes:
        raise DerivationError(f"{label} size out of bounds ({st.st_size} B)")
    data = path.read_bytes()
    if len(data) != st.st_size:
        raise DerivationError(f"{label} changed while reading")
    return data


def _extract_verified_magisk_payloads(
    apk_bytes: bytes,
    expected_apk_size: int,
    expected_apk_sha256: str,
) -> dict[str, bytes]:
    if len(apk_bytes) != expected_apk_size:
        raise DerivationError(
            f"Magisk APK size mismatch: got {len(apk_bytes)} B, expected {expected_apk_size} B"
        )
    actual_sha = _sha256_bytes(apk_bytes)
    if actual_sha != expected_apk_sha256.lower():
        raise DerivationError(
            f"Magisk APK SHA-256 mismatch: got {actual_sha}, expected {expected_apk_sha256.lower()}"
        )
    try:
        with zipfile.ZipFile(io.BytesIO(apk_bytes)) as zf:
            infos = zf.infolist()
            if len(infos) > MAX_APK_ENTRIES:
                raise DerivationError("Magisk APK exceeds entry count limit")
            names = set(zf.namelist())
            payloads: dict[str, bytes] = {}
            for req in REQUIRED_V311_ENTRIES:
                if req not in names:
                    raise DerivationError(f"Magisk APK missing required entry '{req}'")
                data = zf.read(req)
                if not data.startswith(b"\x7fELF"):
                    raise DerivationError(f"Magisk APK entry '{req}' is not an ELF binary")
                payloads[req] = data
            return payloads
    except zipfile.BadZipFile as exc:
        raise DerivationError("Magisk APK is not a valid ZIP archive") from exc


def _derive_once(
    pristine_gz: bytes,
    payloads: dict[str, bytes],
    preinit_device: str | None,
    work_dir: pathlib.Path,
) -> tuple[bytes, str | None, int]:
    try:
        with gzip.GzipFile(fileobj=io.BytesIO(pristine_gz), mode="rb") as gz:
            pristine_cpio = gz.read(MAX_RAMDISK_UNCOMPRESSED_BYTES + 1)
    except OSError as exc:
        raise DerivationError("Pristine ramdisk is not valid gzip") from exc
    if len(pristine_cpio) > MAX_RAMDISK_UNCOMPRESSED_BYTES:
        raise DerivationError("Pristine ramdisk exceeds maximum uncompressed size")

    raw_entries = parse_newc_cpio(pristine_cpio)
    _check_not_already_patched(raw_entries)

    # Deduplicate identical directory entries (stock ramdisk emits "dev" twice).
    dedup: dict[str, CpioEntry] = {}
    fstab_sha: str | None = None
    orig_init: CpioEntry | None = None

    for e in raw_entries:
        if e.name == "fstab.qivplayer":
            fstab_sha = _sha256_bytes(e.data)
        if e.name == "init":
            if not stat.S_ISREG(e.mode):
                raise DerivationError("Pristine ramdisk 'init' must be a regular file")
            orig_init = e
            continue
        existing = dedup.get(e.name)
        if existing is not None:
            if stat.S_ISDIR(existing.mode) and stat.S_ISDIR(e.mode):
                continue
            raise DerivationError(f"Duplicate non-directory CPIO entry '{e.name}'")
        dedup[e.name] = e

    if orig_init is None:
        raise DerivationError("Pristine ramdisk is missing 'init'")

    config_lines = [
        "KEEPVERITY=true",
        "KEEPFORCEENCRYPT=true",
        "RECOVERYMODE=false",
        "VENDORBOOT=false",
    ]
    if preinit_device is not None:
        config_lines.append(f"PREINITDEVICE={preinit_device}")
    config_bytes = ("\n".join(config_lines) + "\n").encode("ascii")

    # Stage compressed payloads inside the ephemeral temp directory to prove
    # clean isolation between independent derivations.
    magisk_xz_path = work_dir / "magisk.xz"
    init_ld_xz_path = work_dir / "init-ld.xz"
    magisk_xz_path.write_bytes(_xz_crc32(payloads["lib/x86_64/libmagisk.so"]))
    init_ld_xz_path.write_bytes(_xz_crc32(payloads["lib/x86_64/libinit-ld.so"]))

    derived_entries = list(dedup.values())
    derived_entries.extend(
        [
            CpioEntry("init", 0o100750, 0, 0, 1, 0, 0, 0, 0, 0, payloads["lib/x86_64/libmagiskinit.so"]),
            CpioEntry("overlay.d", 0o040750, 0, 0, 2, 0, 0, 0, 0, 0, b""),
            CpioEntry("overlay.d/sbin", 0o040750, 0, 0, 2, 0, 0, 0, 0, 0, b""),
            CpioEntry("overlay.d/sbin/magisk.xz", 0o100644, 0, 0, 1, 0, 0, 0, 0, 0, magisk_xz_path.read_bytes()),
            CpioEntry("overlay.d/sbin/init-ld.xz", 0o100644, 0, 0, 1, 0, 0, 0, 0, 0, init_ld_xz_path.read_bytes()),
            CpioEntry(".backup", 0o040000, 0, 0, 2, 0, 0, 0, 0, 0, b""),
            CpioEntry(".backup/.magisk", 0o100000, 0, 0, 1, 0, 0, 0, 0, 0, config_bytes),
            CpioEntry(".backup/init", orig_init.mode, 0, 0, 1, 0, 0, 0, 0, 0, orig_init.data),
        ]
    )

    out_cpio = build_newc_cpio(derived_entries)
    out_gz = _gzip_deterministic(out_cpio)
    return out_gz, fstab_sha, len(derived_entries)


def _atomic_write(path: pathlib.Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=".qiv_tmp_", dir=str(path.parent))
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def derive_developer_ramdisk(
    *,
    pristine_ramdisk: pathlib.Path,
    magisk_apk: pathlib.Path,
    out_ramdisk: pathlib.Path,
    out_manifest: pathlib.Path,
    preinit_device: str | None = None,
    committed_ram_bytes: int = DEFAULT_COMMITTED_RAM_BYTES,
    expected_apk_size: int = PINNED_MAGISK_SIZE,
    expected_apk_sha256: str = PINNED_MAGISK_SHA256,
) -> dict[str, object]:
    check_safe_output_path(out_ramdisk, "output ramdisk")
    check_safe_output_path(out_manifest, "output manifest")
    checked_preinit = validate_preinit_device(preinit_device)

    apk_bytes = _read_regular_file_bytes(magisk_apk, "Magisk APK", max_bytes=32 * 1024 * 1024)
    payloads = _extract_verified_magisk_payloads(apk_bytes, expected_apk_size, expected_apk_sha256)

    pristine_gz = _read_regular_file_bytes(pristine_ramdisk, "pristine ramdisk", max_bytes=128 * 1024 * 1024)

    with (
        tempfile.TemporaryDirectory(prefix="qiv_dev_rd_a_") as dir_a,
        tempfile.TemporaryDirectory(prefix="qiv_dev_rd_b_") as dir_b,
    ):
        derived_a, fstab_sha_a, entry_count_a = _derive_once(
            pristine_gz, payloads, checked_preinit, pathlib.Path(dir_a)
        )
        derived_b, fstab_sha_b, entry_count_b = _derive_once(
            pristine_gz, payloads, checked_preinit, pathlib.Path(dir_b)
        )

    sha_a = _sha256_bytes(derived_a)
    sha_b = _sha256_bytes(derived_b)
    if derived_a != derived_b or sha_a != sha_b or fstab_sha_a != fstab_sha_b or entry_count_a != entry_count_b:
        raise DerivationError("Non-reproducible developer ramdisk derivation detected")

    max_initramfs_bytes = check_initramfs_size_bound(len(derived_a), committed_ram_bytes)

    manifest: dict[str, object] = {
        "schema": 1,
        "tool": "tools/derive_dev_ramdisk.py",
        "magisk_version": PINNED_MAGISK_VERSION if expected_apk_sha256 == PINNED_MAGISK_SHA256 else "synthetic",
        "magisk_version_code": PINNED_MAGISK_VERSION_CODE if expected_apk_sha256 == PINNED_MAGISK_SHA256 else 0,
        "magisk_apk_size_bytes": len(apk_bytes),
        "magisk_apk_sha256": _sha256_bytes(apk_bytes),
        "magisk_signer_sha256": (
            PINNED_MAGISK_SIGNER_SHA256 if expected_apk_sha256 == PINNED_MAGISK_SHA256 else None
        ),
        "pristine_ramdisk_size_bytes": len(pristine_gz),
        "pristine_ramdisk_sha256": _sha256_bytes(pristine_gz),
        "fstab_qivplayer_sha256": fstab_sha_a,
        "preinit_device": checked_preinit,
        "derived_ramdisk_size_bytes": len(derived_a),
        "derived_ramdisk_sha256": sha_a,
        "adb_overlay_headroom_bytes": ADB_OVERLAY_HEADROOM_BYTES,
        "committed_ram_bytes": committed_ram_bytes,
        "max_initramfs_bytes": max_initramfs_bytes,
        "entry_count": entry_count_a,
        "reproducible": True,
    }

    _atomic_write(out_ramdisk, derived_a)
    _atomic_write(out_manifest, (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8"))
    return manifest


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pristine-ramdisk", type=pathlib.Path, required=True)
    parser.add_argument("--magisk-apk", type=pathlib.Path, required=True)
    parser.add_argument("--out-ramdisk", type=pathlib.Path, required=True)
    parser.add_argument("--out-manifest", type=pathlib.Path, required=True)
    parser.add_argument("--preinit-device", type=str, default=None)
    parser.add_argument("--committed-ram-mb", type=int, default=1024)
    args = parser.parse_args(argv)

    if args.committed_ram_mb <= 64:
        print("[derive_dev_ramdisk] ERROR: --committed-ram-mb must exceed 64", file=sys.stderr)
        return 2

    try:
        manifest = derive_developer_ramdisk(
            pristine_ramdisk=args.pristine_ramdisk,
            magisk_apk=args.magisk_apk,
            out_ramdisk=args.out_ramdisk,
            out_manifest=args.out_manifest,
            preinit_device=args.preinit_device,
            committed_ram_bytes=args.committed_ram_mb * 1024 * 1024,
        )
    except DerivationError as exc:
        print(f"[derive_dev_ramdisk] ERROR: {exc}", file=sys.stderr)
        return 1

    print(
        f"[derive_dev_ramdisk] OK sha256={manifest['derived_ramdisk_sha256']} "
        f"bytes={manifest['derived_ramdisk_size_bytes']} reproducible={manifest['reproducible']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
