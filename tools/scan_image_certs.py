#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Scan Android image artifacts (target-files ZIP, signed image ZIP, EROFS stage dir,
or extracted directory) and fail if any APK, APEX, or CAPEX carries a public AOSP
test certificate or APEX payload test key discovered dynamically from the AOSP tree.
"""

from __future__ import annotations

import argparse
import hashlib
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

CERT_SCAN_SUBDIRS = (
    "build/make/target/product/security",
    "packages/modules",
    "packages/apps",
    "packages/providers",
    "system/apex",
    "system/timezone",
    "frameworks",
    "art",
    "bionic",
    "external",
    "hardware",
)

SHA256_RE = re.compile(r"certificate SHA-256 digest:\s*([0-9a-fA-F]{64})")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest().lower()


def cert_pem_sha256(pem_path: pathlib.Path) -> str | None:
    proc = subprocess.run(
        ["openssl", "x509", "-in", str(pem_path), "-noout", "-fingerprint", "-sha256"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0 or "=" not in proc.stdout:
        return None
    fp = proc.stdout.split("=", 1)[1].strip().replace(":", "").lower()
    if len(fp) != 64:
        return None
    return fp


def discover_aosp_test_keys(tree: pathlib.Path) -> tuple[dict[str, list[str]], dict[str, list[str]]]:
    """Dynamically hash every AOSP test .x509.pem certificate and .avbpubkey in the tree."""
    sec_dir = tree / "build/make/target/product/security"
    if not sec_dir.is_dir():
        raise SystemExit(
            f"[scan_image_certs] ERROR: missing AOSP security cert directory: {sec_dir}"
        )

    x509_map: dict[str, list[str]] = {}
    avb_map: dict[str, list[str]] = {}

    for sub in CERT_SCAN_SUBDIRS:
        base = tree / sub
        if not base.is_dir():
            continue
        for pem in sorted(base.rglob("*.x509.pem")):
            fp = cert_pem_sha256(pem)
            if fp:
                x509_map.setdefault(fp, []).append(str(pem.relative_to(tree)))
        for pub in sorted(base.rglob("*.avbpubkey")):
            try:
                digest = sha256_bytes(pub.read_bytes())
            except OSError:
                continue
            avb_map.setdefault(digest, []).append(str(pub.relative_to(tree)))

    if not x509_map:
        raise SystemExit(
            f"[scan_image_certs] ERROR: discovered 0 AOSP test certificates under {tree}"
        )
    return x509_map, avb_map


def find_tool(
    explicit: str | None,
    names: tuple[str, ...],
    aosp_tree: pathlib.Path | None,
    out_dir: pathlib.Path | None,
) -> list[str] | None:
    if explicit:
        p = pathlib.Path(explicit)
        if p.suffix == ".jar":
            java = find_java(aosp_tree)
            return [java, "-jar", str(p)] if java else None
        return [str(p)]

    for name in names:
        found = shutil.which(name)
        if found:
            return [found]

    search_roots: list[pathlib.Path] = []
    if out_dir and out_dir.is_dir():
        search_roots.append(out_dir / "host/linux-x86/framework")
        search_roots.append(out_dir / "host/linux-x86/bin")
    if aosp_tree and aosp_tree.is_dir():
        search_roots.append(aosp_tree / "prebuilts/sdk/tools/linux/lib")
        search_roots.append(aosp_tree / "prebuilts/build-tools/linux-x86/bin")
        search_roots.append(aosp_tree / "prebuilts/sdk/tools/linux/bin")

    for name in names:
        for root in search_roots:
            if not root.is_dir():
                continue
            cand = root / name
            if cand.is_file():
                if cand.suffix == ".jar":
                    java = find_java(aosp_tree)
                    if java:
                        return [java, "-jar", str(cand)]
                    continue
                return [str(cand)]
    return None


def find_java(aosp_tree: pathlib.Path | None) -> str | None:
    if aosp_tree and (aosp_tree / "prebuilts/jdk").is_dir():
        jdk21 = aosp_tree / "prebuilts/jdk/jdk21/linux-x86/bin/java"
        if jdk21.is_file():
            return str(jdk21)
        cands = sorted(
            (aosp_tree / "prebuilts/jdk").glob("**/linux-x86/bin/java"),
            key=lambda p: [int(x) if x.isdigit() else x for x in re.split(r"(\d+)", str(p))],
            reverse=True,
        )
        if cands:
            return str(cands[0])
    return shutil.which("java")


def extract_apk_signers_via_apksigner(
    apk_path: pathlib.Path, apksigner_cmd: list[str]
) -> set[str] | None:
    proc = subprocess.run(
        [*apksigner_cmd, "verify", "--print-certs", str(apk_path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return None
    fps = {m.group(1).lower() for m in SHA256_RE.finditer(proc.stdout)}
    return fps if fps else None


def extract_apk_signers_via_pkcs7(apk_path: pathlib.Path) -> set[str]:
    """Fallback v1 signature extractor using openssl pkcs7 when apksigner is unavailable."""
    fps: set[str] = set()
    with zipfile.ZipFile(apk_path, "r") as zf:
        sig_entries = [
            n
            for n in zf.namelist()
            if n.startswith("META-INF/")
            and n.upper().endswith((".RSA", ".DSA", ".EC"))
            and "/" not in n[len("META-INF/") :]
        ]
        for entry in sig_entries:
            der = zf.read(entry)
            p1 = subprocess.run(
                ["openssl", "pkcs7", "-inform", "DER", "-print_certs"],
                input=der,
                capture_output=True,
                check=False,
            )
            if p1.returncode != 0:
                continue
            pem_blob = p1.stdout.decode("ascii", errors="ignore")
            for block in pem_blob.split("-----END CERTIFICATE-----"):
                if "-----BEGIN CERTIFICATE-----" not in block:
                    continue
                cert_pem = (
                    block[block.index("-----BEGIN CERTIFICATE-----") :]
                    + "-----END CERTIFICATE-----\n"
                )
                p2 = subprocess.run(
                    ["openssl", "x509", "-noout", "-fingerprint", "-sha256"],
                    input=cert_pem,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                if p2.returncode == 0 and "=" in p2.stdout:
                    fp = p2.stdout.split("=", 1)[1].strip().replace(":", "").lower()
                    if len(fp) == 64:
                        fps.add(fp)
    return fps


def signer_fingerprints(
    pkg_path: pathlib.Path, apksigner_cmd: list[str] | None
) -> set[str]:
    if apksigner_cmd is not None:
        fps = extract_apk_signers_via_apksigner(pkg_path, apksigner_cmd)
        if fps is not None:
            return fps
    return extract_apk_signers_via_pkcs7(pkg_path)


def scan_package(
    pkg_path: pathlib.Path,
    display_name: str,
    x509_map: dict[str, list[str]],
    avb_map: dict[str, list[str]],
    apksigner_cmd: list[str] | None,
    deapexer_ctx: tuple[list[str], list[str] | None, list[str] | None] | None,
    tmp_root: pathlib.Path,
    violations: list[str],
    counters: dict[str, int],
) -> None:
    suffix = pkg_path.suffix.lower()
    if suffix == ".apk":
        counters["apks"] += 1
    else:
        counters["apexes"] += 1

    fps = signer_fingerprints(pkg_path, apksigner_cmd)
    if not fps:
        violations.append(f"{display_name}: unable to verify/extract signer certificates")
    else:
        for fp in sorted(fps):
            if fp in x509_map:
                violations.append(
                    f"{display_name}: container signed by AOSP test cert {fp} ({x509_map[fp][0]})"
                )

    if suffix == ".capex":
        with zipfile.ZipFile(pkg_path, "r") as zf:
            if "original_apex" not in zf.namelist():
                violations.append(f"{display_name}: missing original_apex inside .capex")
                return
            inner = tmp_root / f"inner_{counters['apexes']}.apex"
            inner.write_bytes(zf.read("original_apex"))
            try:
                scan_package(
                    inner,
                    f"{display_name}!original_apex",
                    x509_map,
                    avb_map,
                    apksigner_cmd,
                    deapexer_ctx,
                    tmp_root,
                    violations,
                    counters,
                )
            finally:
                inner.unlink(missing_ok=True)
    elif suffix == ".apex":
        with zipfile.ZipFile(pkg_path, "r") as zf:
            if "apex_pubkey" in zf.namelist():
                pubkey_digest = sha256_bytes(zf.read("apex_pubkey"))
                if pubkey_digest in avb_map:
                    violations.append(
                        f"{display_name}: payload apex_pubkey matches AOSP test key "
                        f"{pubkey_digest} ({avb_map[pubkey_digest][0]})"
                    )
        if deapexer_ctx is not None:
            deapexer_cmd, debugfs_cmd, fsck_erofs_cmd = deapexer_ctx
            apex_out = tmp_root / f"apex_payload_{counters['apexes']}"
            cmd = [*deapexer_cmd]
            if debugfs_cmd:
                cmd.extend(["--debugfs_path", debugfs_cmd[0]])
            if fsck_erofs_cmd:
                cmd.extend(["--fsckerofs_path", fsck_erofs_cmd[0]])
            cmd.extend(["extract", str(pkg_path), str(apex_out)])
            proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if proc.returncode == 0 and apex_out.is_dir():
                try:
                    for nested in sorted(apex_out.rglob("*.apk")):
                        if nested.is_file() and not nested.is_symlink():
                            rel = nested.relative_to(apex_out).as_posix()
                            scan_package(
                                nested,
                                f"{display_name}!{rel}",
                                x509_map,
                                avb_map,
                                apksigner_cmd,
                                None,
                                tmp_root,
                                violations,
                                counters,
                            )
                finally:
                    shutil.rmtree(apex_out, ignore_errors=True)


def extract_erofs_image(
    erofs_img: pathlib.Path,
    dst_dir: pathlib.Path,
    fsck_erofs_cmd: list[str],
) -> None:
    dst_dir.mkdir(parents=True, exist_ok=True)
    proc = subprocess.run(
        [*fsck_erofs_cmd, f"--extract={dst_dir}", "--overwrite", str(erofs_img)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise SystemExit(
            f"[scan_image_certs] ERROR: fsck.erofs failed on {erofs_img} "
            f"(rc={proc.returncode}): {proc.stderr.strip()}"
        )


def scan_directory(
    root: pathlib.Path,
    label_prefix: str,
    x509_map: dict[str, list[str]],
    avb_map: dict[str, list[str]],
    apksigner_cmd: list[str] | None,
    deapexer_ctx: tuple[list[str], list[str] | None, list[str] | None] | None,
    tmp_root: pathlib.Path,
    violations: list[str],
    counters: dict[str, int],
) -> None:
    for path in sorted(root.rglob("*")):
        if not path.is_file() or path.is_symlink():
            continue
        if path.suffix.lower() not in (".apk", ".apex", ".capex"):
            continue
        rel = path.relative_to(root).as_posix()
        scan_package(
            path,
            f"{label_prefix}{rel}",
            x509_map,
            avb_map,
            apksigner_cmd,
            deapexer_ctx,
            tmp_root,
            violations,
            counters,
        )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Fail if any APK/APEX in an Android image carries a public AOSP test key."
    )
    parser.add_argument("--tree", required=True, type=pathlib.Path, help="AOSP source tree root")
    parser.add_argument("--out-dir", type=pathlib.Path, default=None, help="Optional AOSP out dir")
    parser.add_argument("--apksigner", default=None, help="Explicit apksigner binary or .jar path")
    parser.add_argument("--fsck-erofs", default=None, help="Explicit fsck.erofs binary path")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--image-zip", type=pathlib.Path, help="Signed img_from_target_files ZIP")
    group.add_argument("--target-files", type=pathlib.Path, help="AOSP target-files ZIP")
    group.add_argument("--stage-dir", type=pathlib.Path, help="Staged directory with *.erofs.img")
    group.add_argument("--dir", type=pathlib.Path, help="Extracted filesystem directory")
    args = parser.parse_args(argv)

    x509_map, avb_map = discover_aosp_test_keys(args.tree)
    apksigner_cmd = find_tool(
        args.apksigner,
        ("apksigner.jar", "apksigner"),
        args.tree,
        args.out_dir,
    )
    fsck_erofs_cmd = find_tool(
        args.fsck_erofs,
        ("fsck.erofs",),
        args.tree,
        args.out_dir,
    )
    deapexer_cmd = find_tool(None, ("deapexer",), args.tree, args.out_dir)
    debugfs_cmd = find_tool(None, ("debugfs_static", "debugfs"), args.tree, args.out_dir)
    deapexer_ctx = (
        (deapexer_cmd, debugfs_cmd, fsck_erofs_cmd) if deapexer_cmd is not None else None
    )

    violations: list[str] = []
    counters = {"apks": 0, "apexes": 0}

    with tempfile.TemporaryDirectory(prefix="qiv_cert_scan_") as td:
        tmp_root = pathlib.Path(td)

        if args.dir is not None:
            if not args.dir.is_dir():
                raise SystemExit(f"[scan_image_certs] ERROR: directory not found: {args.dir}")
            scan_directory(
                args.dir,
                "",
                x509_map,
                avb_map,
                apksigner_cmd,
                deapexer_ctx,
                tmp_root,
                violations,
                counters,
            )
        elif args.target_files is not None:
            if not args.target_files.is_file():
                raise SystemExit(
                    f"[scan_image_certs] ERROR: target-files ZIP not found: {args.target_files}"
                )
            with zipfile.ZipFile(args.target_files, "r") as zf:
                for info in sorted(zf.infolist(), key=lambda i: i.filename):
                    name = info.filename
                    if info.is_dir():
                        continue
                    lower = name.lower()
                    if not lower.endswith((".apk", ".apex", ".capex")):
                        continue
                    if not name.startswith(("SYSTEM/", "VENDOR/", "PRODUCT/", "SYSTEM_EXT/", "ODM/")):
                        continue
                    pkg_tmp = tmp_root / f"tf_{counters['apks'] + counters['apexes']}{pathlib.Path(name).suffix.lower()}"
                    pkg_tmp.write_bytes(zf.read(name))
                    try:
                        scan_package(
                            pkg_tmp,
                            name,
                            x509_map,
                            avb_map,
                            apksigner_cmd,
                            deapexer_ctx,
                            tmp_root,
                            violations,
                            counters,
                        )
                    finally:
                        pkg_tmp.unlink(missing_ok=True)
        elif args.image_zip is not None:
            if not args.image_zip.is_file():
                raise SystemExit(
                    f"[scan_image_certs] ERROR: image ZIP not found: {args.image_zip}"
                )
            if fsck_erofs_cmd is None:
                raise SystemExit(
                    "[scan_image_certs] ERROR: fsck.erofs not found (required to inspect EROFS images)"
                )
            with zipfile.ZipFile(args.image_zip, "r") as zf:
                imgs = [n for n in ("system.img", "vendor.img") if n in zf.namelist()]
                if not imgs:
                    raise SystemExit(
                        f"[scan_image_certs] ERROR: no system.img/vendor.img in {args.image_zip}"
                    )
                for img_name in imgs:
                    img_file = tmp_root / img_name
                    img_file.write_bytes(zf.read(img_name))
                    out_sub = tmp_root / f"extract_{img_name}"
                    extract_erofs_image(img_file, out_sub, fsck_erofs_cmd)
                    scan_directory(
                        out_sub,
                        f"{img_name}:/",
                        x509_map,
                        avb_map,
                        apksigner_cmd,
                        deapexer_ctx,
                        tmp_root,
                        violations,
                        counters,
                    )
                    shutil.rmtree(out_sub, ignore_errors=True)
                    img_file.unlink(missing_ok=True)
        elif args.stage_dir is not None:
            if not args.stage_dir.is_dir():
                raise SystemExit(
                    f"[scan_image_certs] ERROR: stage directory not found: {args.stage_dir}"
                )
            if fsck_erofs_cmd is None:
                raise SystemExit(
                    "[scan_image_certs] ERROR: fsck.erofs not found (required to inspect EROFS images)"
                )
            imgs = [
                p
                for p in (
                    args.stage_dir / "system.erofs.img",
                    args.stage_dir / "vendor.erofs.img",
                )
                if p.is_file()
            ]
            if not imgs:
                raise SystemExit(
                    f"[scan_image_certs] ERROR: no system.erofs.img/vendor.erofs.img under {args.stage_dir}"
                )
            for img_file in imgs:
                out_sub = tmp_root / f"extract_{img_file.name}"
                extract_erofs_image(img_file, out_sub, fsck_erofs_cmd)
                scan_directory(
                    out_sub,
                    f"{img_file.name}:/",
                    x509_map,
                    avb_map,
                    apksigner_cmd,
                    deapexer_ctx,
                    tmp_root,
                    violations,
                    counters,
                )
                shutil.rmtree(out_sub, ignore_errors=True)

    total = counters["apks"] + counters["apexes"]
    print(
        f"[scan_image_certs] scanned_apks={counters['apks']} scanned_apexes={counters['apexes']} "
        f"test_x509={len(x509_map)} test_avbpubkeys={len(avb_map)} violations={len(violations)}"
    )
    if total == 0:
        print("[scan_image_certs] ERROR: scanned 0 APK/APEX artifacts", file=sys.stderr)
        return 1
    if violations:
        for v in violations:
            print(f"  FAIL: {v}", file=sys.stderr)
        return 1
    print("[scan_image_certs] PASSED: zero AOSP test certificates or APEX test keys detected.")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
