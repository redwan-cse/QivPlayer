#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Write IMAGE_MANIFEST.json for a staged QivPlayer Android image (Phase 7A.5 S5.4).

Traceability only, not a security boundary: whoever can replace an image can
replace the manifest. All ABI values are parsed dynamically from repository
headers at build time rather than hard-coded.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import pathlib
import re
import subprocess
import sys

REPO_ROOT_DEFAULT = pathlib.Path(__file__).resolve().parent.parent


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(4 * 1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def sha256_lf_normalized(path: pathlib.Path) -> str:
    data = path.read_bytes().replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


def parse_define_int(path: pathlib.Path, macro: str) -> int:
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^\s*#define\s+{re.escape(macro)}\s+(0x[0-9a-fA-F]+|\d+)[uUlL]*\b", text, re.MULTILINE)
    if not m:
        raise RuntimeError(f"Could not find #define {macro} in {path}")
    return int(m.group(1), 0)


def read_abi_from_headers(repo_root: pathlib.Path) -> dict[str, object]:
    asg_hdr = repo_root / "common" / "include" / "qiv" / "abi" / "qiv_asg_abi.h"
    vk_hdr = repo_root / "common" / "generated" / "vk" / "vk_qiv_opcodes.h"
    gralloc_hdr = repo_root / "guest" / "android" / "hardware" / "qiv" / "gralloc" / "qiv_gralloc_handle.h"
    rc_hdr = repo_root / "common" / "generated" / "gfx" / "dec" / "renderControl_qiv_opcodes.h"

    asg_ver = parse_define_int(asg_hdr, "QIV_ASG_VERSION")
    vk_wire = parse_define_int(vk_hdr, "QIV_VK_WIRE_PROTOCOL_VERSION")
    vk_hash = parse_define_int(vk_hdr, "QIV_VK_OPCODE_TABLE_HASH")
    gralloc_ints = parse_define_int(gralloc_hdr, "QIV_GRALLOC_HANDLE_NUM_INTS")
    rc_sha = sha256_lf_normalized(rc_hdr)

    return {
        "asg": asg_ver,
        "vk_wire": vk_wire,
        "vk_opcode_hash": f"0x{vk_hash:016x}",
        "gralloc_handle_ints": gralloc_ints,
        "render_control_sha256": rc_sha,
    }


def read_kernel_build_metadata(repo_root: pathlib.Path) -> tuple[str, str]:
    script = repo_root / "guest" / "kernel" / "scripts" / "build_kernel.sh"
    text = script.read_text(encoding="utf-8")
    m_ver = re.search(r'^KERNEL_VERSION="([^"]+)"', text, re.MULTILINE)
    m_sha = re.search(r'^KERNEL_TARBALL_SHA256="([^"]+)"', text, re.MULTILINE)
    if not m_ver or not m_sha:
        raise RuntimeError(f"Could not parse KERNEL_VERSION / KERNEL_TARBALL_SHA256 from {script}")

    def unwrap_bash_default(val: str) -> str:
        m = re.fullmatch(r"\$\{[A-Za-z_][A-Za-z0-9_]*:-([^}]+)\}", val)
        return m.group(1) if m else val

    ver = unwrap_bash_default(m_ver.group(1))
    sha = unwrap_bash_default(m_sha.group(1)).lower()
    if not re.fullmatch(r"[0-9a-f]{64}", sha):
        raise RuntimeError(f"Parsed KERNEL_TARBALL_SHA256 is not 64 hex chars: {sha!r}")
    return ver, sha


def resolve_git_commit_and_dirty(repo_root: pathlib.Path, commit_override: str, dirty_override: str) -> tuple[str, bool]:
    if commit_override:
        if not re.fullmatch(r"[0-9a-fA-F]{40}", commit_override):
            raise RuntimeError(f"--repo-commit must be a 40-char hex SHA (got {commit_override!r})")
        commit = commit_override.lower()
        if dirty_override in ("true", "1", "yes"):
            return commit, True
        if dirty_override in ("false", "0", "no"):
            return commit, False
        return commit, False

    commit = subprocess.check_output(
        ["git", "-C", str(repo_root), "rev-parse", "HEAD"],
        text=True,
    ).strip().lower()
    if dirty_override in ("true", "1", "yes"):
        dirty = True
    elif dirty_override in ("false", "0", "no"):
        dirty = False
    else:
        status = subprocess.check_output(
            ["git", "-C", str(repo_root), "status", "--porcelain"],
            text=True,
        ).strip()
        dirty = bool(status)
    return commit, dirty


def collect_cert_hashes(certs_dir: pathlib.Path | None, extra_hashes: list[str]) -> list[str]:
    hashes: set[str] = set()
    for h in extra_hashes:
        norm = h.strip().lower()
        if re.fullmatch(r"[0-9a-f]{64}", norm):
            hashes.add(norm)
        else:
            raise RuntimeError(f"Invalid --cert-sha256 value: {h!r}")
    if certs_dir is not None and certs_dir.is_dir():
        for pem in sorted(certs_dir.glob("*.x509.pem")):
            hashes.add(sha256_file(pem))
    return sorted(hashes)


def validate_shipping_kernel_config(kernel_config: pathlib.Path) -> None:
    text = kernel_config.read_text(encoding="utf-8", errors="replace")
    required = (
        "CONFIG_SECURITY_SELINUX",
        "CONFIG_QIV_BUS",
    )
    missing = [
        opt for opt in required
        if not re.search(rf"^{re.escape(opt)}=y$", text, re.MULTILINE)
    ]
    if missing:
        raise RuntimeError(
            f"Refusing to record non-QivPlayer or incomplete kernel config ({kernel_config}) as 'shipping': "
            f"required option(s) missing: {', '.join(missing)}"
        )
    forbidden = (
        "CONFIG_DEBUG_FS",
        "CONFIG_USER_NS",
        "CONFIG_SECURITY_SELINUX_DEVELOP",
    )
    enabled: list[str] = []
    for opt in forbidden:
        if re.search(rf"^{re.escape(opt)}=[ym]\b", text, re.MULTILINE):
            enabled.append(opt)
    if enabled:
        raise RuntimeError(
            f"Refusing to record development kernel config ({kernel_config}) as 'shipping': "
            f"forbidden option(s) enabled: {', '.join(enabled)}"
        )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Generate IMAGE_MANIFEST.json for a staged Android image.")
    parser.add_argument("--repo-root", type=pathlib.Path, default=REPO_ROOT_DEFAULT)
    parser.add_argument("--stage-dir", type=pathlib.Path, required=True)
    parser.add_argument("--flavour", choices=("dev", "shipping"), required=True)
    parser.add_argument("--lunch-target", required=True)
    parser.add_argument("--repo-commit", default="")
    parser.add_argument("--repo-dirty", default="")
    parser.add_argument("--kernel-flavour", choices=("dev", "shipping"), default="")
    parser.add_argument("--kernel-image", type=pathlib.Path, default=None)
    parser.add_argument("--kernel-config", type=pathlib.Path, default=None)
    parser.add_argument("--aosp-manifest", type=pathlib.Path, default=None)
    parser.add_argument("--signing-kind", default="")
    parser.add_argument("--signing-certs-dir", type=pathlib.Path, default=None)
    parser.add_argument("--cert-sha256", action="append", default=[])
    parser.add_argument("--verified-boot", choices=("off", "on"), default="off")
    args = parser.parse_args(argv)

    repo_root = args.repo_root.resolve()
    stage_dir = args.stage_dir.resolve()
    if not stage_dir.is_dir():
        raise RuntimeError(f"Stage directory does not exist: {stage_dir}")

    repo_commit, repo_dirty = resolve_git_commit_and_dirty(repo_root, args.repo_commit, args.repo_dirty)
    abi = read_abi_from_headers(repo_root)
    kernel_ver, kernel_tarball_sha = read_kernel_build_metadata(repo_root)

    kernel_flavour = args.kernel_flavour or args.flavour
    if args.flavour == "shipping" and kernel_flavour != "shipping":
        raise RuntimeError("Shipping image manifest cannot pair flavour='shipping' with kernel.flavour!='shipping'.")
    is_shipping = (args.flavour == "shipping") or (kernel_flavour == "shipping")

    if is_shipping:
        if args.kernel_image is None or args.kernel_config is None:
            raise RuntimeError(
                "Shipping manifest requires explicit --kernel-image and --kernel-config "
                "(will not default to build/guest/ development kernel artifacts)."
            )
        kernel_image = args.kernel_image.resolve()
        kernel_config = args.kernel_config.resolve()
        if not kernel_image.is_file():
            raise RuntimeError(f"Shipping kernel image does not exist: {kernel_image}")
        if not kernel_config.is_file():
            raise RuntimeError(f"Shipping kernel config does not exist: {kernel_config}")
        validate_shipping_kernel_config(kernel_config)
    else:
        kernel_image = args.kernel_image if args.kernel_image is not None else (repo_root / "build" / "guest" / "bzImage")
        kernel_config = args.kernel_config if args.kernel_config is not None else (repo_root / "build" / "guest" / "kernel.config")

    aosp_manifest = args.aosp_manifest if args.aosp_manifest is not None else (stage_dir / "manifest-pinned.xml")
    if is_shipping and not aosp_manifest.is_file():
        raise RuntimeError(f"Shipping manifest requires pinned AOSP source manifest: {aosp_manifest}")

    aosp_manifest_sha = sha256_file(aosp_manifest) if aosp_manifest.is_file() else ""
    kernel_config_sha = sha256_file(kernel_config) if kernel_config.is_file() else ""

    signing_kind = args.signing_kind or ("aosp-test-keys" if args.flavour == "dev" else "owner-release-keys")
    if args.flavour == "shipping" and signing_kind == "aosp-test-keys":
        raise RuntimeError("Shipping manifest cannot record signing.kind='aosp-test-keys'.")
    cert_hashes = collect_cert_hashes(args.signing_certs_dir, args.cert_sha256)
    if args.flavour == "shipping" and not cert_hashes:
        raise RuntimeError("Shipping manifest requires at least one signing certificate hash (--signing-certs-dir or --cert-sha256).")

    images: dict[str, str] = {}
    for fname in ("system.erofs.img", "vendor.erofs.img", "android-ramdisk.cpio.gz"):
        fpath = stage_dir / fname
        if fpath.is_file():
            images[fname] = sha256_file(fpath)
        elif args.flavour == "shipping":
            raise RuntimeError(f"Shipping manifest missing required staged image: {fpath}")
    if kernel_image.is_file():
        images["bzImage"] = sha256_file(kernel_image)
    elif is_shipping:
        raise RuntimeError(f"Shipping manifest missing required kernel image: {kernel_image}")

    manifest = {
        "schema": 1,
        "repo_commit": repo_commit,
        "repo_dirty": repo_dirty,
        "flavour": args.flavour,
        "lunch_target": args.lunch_target,
        "aosp_manifest_sha256": aosp_manifest_sha,
        "kernel": {
            "version": kernel_ver,
            "flavour": kernel_flavour,
            "tarball_sha256": kernel_tarball_sha,
            "config_sha256": kernel_config_sha,
        },
        "signing": {
            "kind": signing_kind,
            "cert_sha256": cert_hashes,
            "verified_boot": args.verified_boot,
        },
        "abi": abi,
        "images": images,
        "built_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    }

    out_path = stage_dir / "IMAGE_MANIFEST.json"
    tmp_path = stage_dir / "IMAGE_MANIFEST.json.tmp"
    tmp_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8", newline="\n")
    tmp_path.replace(out_path)
    print(
        f"[QivPlayer Image Manifest] Wrote {out_path} "
        f"(commit={repo_commit[:7]}, flavour={args.flavour}, asg={abi['asg']}, "
        f"vk_wire={abi['vk_wire']}, vk_opcode_hash={abi['vk_opcode_hash']}, "
        f"gralloc_ints={abi['gralloc_handle_ints']}, images={len(images)})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
