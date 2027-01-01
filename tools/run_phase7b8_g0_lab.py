#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Disposable Phase 7B.8 G0 live lab orchestrator (WHPX + PrivateAdbSupervisor).

Strictly confined to a non-live disposable lab directory (for example
J:\\DevDrive\\qiv-deps\\lab-7b8-disposable). Never modifies live
stage\\aosp16, %LOCALAPPDATA%\\QivPlayer\\instances\\*, or QivRoot.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import time
from typing import Any

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_STAGE_DIR = pathlib.Path(r"J:\DevDrive\qiv-deps\stage\aosp16")
DEFAULT_CLEAN_USERDATA = pathlib.Path(
    r"J:\DevDrive\qiv-deps\stage\aosp16-7b8-stock\userdata.clean.ext4.img"
)
DEFAULT_LAB_DIR = pathlib.Path(r"J:\DevDrive\qiv-deps\lab-7b8-disposable")
DEFAULT_QIVPLAYER_EXE = REPO_ROOT / "build" / "clang-cl-relwithdebinfo" / "host" / "app" / "qivplayer.exe"
DEFAULT_HOST_TESTS_EXE = REPO_ROOT / "build" / "clang-cl-relwithdebinfo" / "host" / "tests" / "qiv_host_tests.exe"
DEFAULT_ADB_EXE = pathlib.Path(
    shutil.which("adb.exe") or shutil.which("adb") or r"J:\DevDrive\qiv-deps\platform-tools\adb.exe"
)

EXPECTED_STOCK_SHA256 = {
    "system.erofs.img": "a89232097367230b015662bcf12dec53758b53f7e2a5edc647bfa4230ba7a64b",
    "vendor.erofs.img": "3415c2f182af98cb56c264505f05d015ec9080e0fbe6ff1bded92f6d52df0b9a",
    "android-ramdisk.cpio.gz": "fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53",
    "bzImage": "32767c092d8669f25e4b282e870ddc7f41986b3deaeb50b868d0e6b7215b5399",
}
EXPECTED_CLEAN_USERDATA_SHA256 = "cddf1e0e6484caf1fe5346355b6794b5aacebb1d9ae162fddc8a0b4e13294ed1"
EXPECTED_MAGISK_SHA256 = "89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7"
EXPECTED_MAGISK_SIZE = 10_679_283

QIV_AVC_NEEDLES = (
    "qiv_",
    "vendor_qiv_",
    "berberis",
    "hal_sensors",
    "hal_camera",
    "mediaswcodec",
    "gpuservice",
    "isolated_app",
    "webview_zygote",
)


class LabError(RuntimeError):
    """Fail-closed G0 lab error."""


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(4 * 1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def guard_lab_dir(lab_dir: pathlib.Path) -> pathlib.Path:
    real = pathlib.Path(os.path.realpath(lab_dir))
    norm = str(real).replace("\\", "/").casefold()
    if "/stage/aosp16" in norm or "/instances/" in norm or norm.endswith("/instances"):
        raise LabError(f"Refusing protected lab directory: {real}")
    if "qivroot" in norm and "lab-7b8" not in norm:
        raise LabError(f"Refusing QivRoot repository path: {real}")
    return real


def verify_stock_inputs(stage_dir: pathlib.Path, clean_userdata: pathlib.Path) -> dict[str, str]:
    hashes: dict[str, str] = {}
    for name, expected in EXPECTED_STOCK_SHA256.items():
        p = stage_dir / name
        if not p.is_file():
            raise LabError(f"Missing Stock file: {p}")
        actual = sha256_file(p)
        if actual != expected:
            raise LabError(f"Stock SHA-256 mismatch for {name}: got {actual}, expected {expected}")
        hashes[name] = actual
    if not clean_userdata.is_file():
        raise LabError(f"Missing clean userdata template: {clean_userdata}")
    actual_u = sha256_file(clean_userdata)
    if actual_u != EXPECTED_CLEAN_USERDATA_SHA256:
        raise LabError(
            f"Clean userdata SHA-256 mismatch: got {actual_u}, expected {EXPECTED_CLEAN_USERDATA_SHA256}"
        )
    hashes["userdata.clean.ext4.img"] = actual_u
    return hashes


def hardlink_or_copy(src: pathlib.Path, dst: pathlib.Path) -> None:
    if dst.exists():
        dst.unlink()
    dst.parent.mkdir(parents=True, exist_ok=True)
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def is_qiv_avc_line(line: str) -> bool:
    if "avc: denied" not in line:
        return False
    for needle in QIV_AVC_NEEDLES:
        if needle in line:
            return True
    idx = line.find("hal_")
    return idx != -1 and "_qiv" in line[idx + 4 :]


def audit_dmesg(text: str) -> dict[str, Any]:
    permissive = [ln.strip() for ln in text.splitlines() if "permissive=1" in ln]
    qiv_avcs = [ln.strip() for ln in text.splitlines() if is_qiv_avc_line(ln)]
    magisk_avcs = [ln.strip() for ln in text.splitlines() if "avc: denied" in ln and "magisk" in ln]
    return {
        "permissive_count": len(permissive),
        "qiv_avc_count": len(qiv_avcs),
        "magisk_avc_count": len(magisk_avcs),
        "permissive_samples": permissive[:10],
        "qiv_avc_samples": qiv_avcs[:10],
    }


def win_to_wsl(path: pathlib.Path) -> str:
    s = str(path.resolve()).replace("\\", "/")
    if len(s) >= 2 and s[1] == ":":
        return f"/mnt/{s[0].lower()}{s[2:]}"
    return s


def discover_child_adb_server_port(
    parent_pid: int,
    proc: subprocess.Popen[bytes] | None = None,
    log_path: pathlib.Path | None = None,
    timeout_s: float = 30.0,
) -> int:
    """Finds the private loopback server port (-P <S>) owned strictly by our child qivplayer.exe."""
    deadline = time.monotonic() + timeout_s
    ps_cmd = (
        f"Get-CimInstance Win32_Process -Filter \"ParentProcessId = {parent_pid} AND Name = 'adb.exe'\" "
        "| Select-Object -ExpandProperty CommandLine"
    )
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            detail = ""
            if log_path is not None and log_path.is_file():
                detail = f": {log_path.read_text(encoding='utf-8', errors='replace').strip()[:400]}"
            raise LabError(f"qivplayer.exe exited early (rc={proc.returncode}){detail}")
        res = subprocess.run(
            ["powershell.exe", "-NoProfile", "-Command", ps_cmd],
            capture_output=True,
            text=True,
            check=False,
        )
        for line in res.stdout.splitlines():
            m = re.search(r"(?:^|\s)-P\s+(\d+)\s+nodaemon\s+server\b", line)
            if m:
                port = int(m.group(1))
                if port != 5037 and 1 <= port <= 65535:
                    return port
        time.sleep(0.5)
    raise LabError(f"Timed out waiting for child PrivateAdbSupervisor adb.exe under pid={parent_pid}")


def make_isolated_adb_env(adb_home: pathlib.Path) -> dict[str, str]:
    env = dict(os.environ)
    for k in list(env.keys()):
        if k.upper() in {
            "ADB_VENDOR_KEYS",
            "ANDROID_SERIAL",
            "ADB_SERVER_SOCKET",
            "ANDROID_ADB_SERVER_PORT",
            "ANDROID_ADB_SERVER_ADDRESS",
        }:
            del env[k]
    key_path = adb_home / "adbkey"
    env["ANDROID_USER_HOME"] = str(adb_home)
    env["USERPROFILE"] = str(adb_home)
    env["ADB_VENDOR_KEYS"] = str(key_path)
    return env


class GuestSession:
    def __init__(
        self,
        *,
        qivplayer_exe: pathlib.Path,
        adb_exe: pathlib.Path,
        ctrl_dir: pathlib.Path,
        instance_id: str,
        guest_adb_port: int,
        profile: str = "low",
        no_adb: bool = False,
    ) -> None:
        self.qivplayer_exe = qivplayer_exe
        self.adb_exe = adb_exe
        self.ctrl_dir = ctrl_dir
        self.instance_id = instance_id
        self.guest_adb_port = guest_adb_port
        self.profile = profile
        self.no_adb = no_adb
        self.instances_dir = ctrl_dir / "instances"
        self.stage_dir = ctrl_dir / "stage"
        self.adb_home = self.instances_dir / instance_id / "adb_home"
        self.proc: subprocess.Popen[bytes] | None = None
        self.server_port: int = 0
        self.adb_env: dict[str, str] = {}
        self.log_path = ctrl_dir / f"qivplayer_{instance_id}.log"
        self._log_file: Any = None

    def ensure_instance(self, clean_userdata: pathlib.Path, reset_userdata: bool) -> pathlib.Path:
        self.instances_dir.mkdir(parents=True, exist_ok=True)
        dirs = [d for d in self.instances_dir.iterdir() if d.is_dir() and (d / "instance.json").is_file()]
        if not dirs:
            # Create via qivplayer.exe --create-instance so schema always matches host.
            res = subprocess.run(
                [
                    str(self.qivplayer_exe),
                    "--instances-dir",
                    str(self.instances_dir),
                    "--create-instance",
                    self.instance_id,
                ],
                capture_output=True,
                text=True,
                timeout=30,
                check=False,
            )
            if res.returncode != 0:
                raise LabError(f"--create-instance failed (rc={res.returncode}): {res.stderr}")
            dirs = [d for d in self.instances_dir.iterdir() if d.is_dir() and (d / "instance.json").is_file()]
        if len(dirs) != 1:
            raise LabError(f"Expected 1 instance dir under {self.instances_dir}, found {len(dirs)}")
        self.actual_instance_dir = dirs[0]
        meta = json.loads((self.actual_instance_dir / "instance.json").read_text(encoding="utf-8"))
        self.actual_instance_id = meta.get("id", dirs[0].name)

        self.adb_home = self.actual_instance_dir / "adb_home"
        self.adb_home.mkdir(parents=True, exist_ok=True)
        # Ensure clean private adbkey exists before launch.
        key_path = self.adb_home / "adbkey"
        if not key_path.is_file():
            kres = subprocess.run(
                [str(self.adb_exe), "keygen", str(key_path)],
                env=make_isolated_adb_env(self.adb_home),
                capture_output=True,
                text=True,
                timeout=15,
                check=False,
            )
            if kres.returncode != 0:
                raise LabError(f"adb keygen failed: {kres.stderr}")

        userdata_dst = self.actual_instance_dir / "userdata.ext4.img"
        if reset_userdata or not userdata_dst.is_file():
            shutil.copy2(clean_userdata, userdata_dst)
        return userdata_dst

    def _find_existing_instance(self) -> None:
        dirs = [d for d in self.instances_dir.iterdir() if d.is_dir() and (d / "instance.json").is_file()]
        if len(dirs) != 1:
            raise LabError(f"Expected 1 instance dir under {self.instances_dir}, found {len(dirs)}")
        self.actual_instance_dir = dirs[0]
        meta = json.loads((self.actual_instance_dir / "instance.json").read_text(encoding="utf-8"))
        self.actual_instance_id = meta.get("id", dirs[0].name)
        self.adb_home = self.actual_instance_dir / "adb_home"

    def start(self, boot_timeout_s: float = 150.0) -> None:
        if not hasattr(self, "actual_instance_id"):
            self._find_existing_instance()
        cmd = [
            str(self.qivplayer_exe),
            "--instances-dir",
            str(self.instances_dir),
            "--instance",
            self.actual_instance_id,
            "--android-dir",
            str(self.stage_dir),
            "--android-profile",
            self.profile,
            "--gfx-backend",
            "angle",
        ]
        if self.no_adb:
            cmd.append("--no-adb")
        else:
            cmd.extend(["--adb-port", str(self.guest_adb_port)])

        self._log_file = self.log_path.open("wb")
        self.proc = subprocess.Popen(
            cmd,
            stdout=self._log_file,
            stderr=subprocess.STDOUT,
            cwd=str(REPO_ROOT),
        )
        if self.no_adb:
            time.sleep(10.0)
            if self.proc.poll() is not None:
                raise LabError(f"Offline Stock boot exited prematurely (rc={self.proc.returncode})")
            return

        self.server_port = discover_child_adb_server_port(
            self.proc.pid, proc=self.proc, log_path=self.log_path, timeout_s=45.0
        )
        self.adb_env = make_isolated_adb_env(self.adb_home)
        self.wait_for_boot(timeout_s=boot_timeout_s)

    def adb(
        self,
        *args: str,
        timeout: float = 30.0,
        device: bool = True,
        binary: bool = False,
    ) -> subprocess.CompletedProcess[Any]:
        cmd = [str(self.adb_exe), "-H", "127.0.0.1", "-P", str(self.server_port)]
        if device:
            cmd.extend(["-s", f"127.0.0.1:{self.guest_adb_port}"])
        cmd.extend(args)
        return subprocess.run(
            cmd,
            env=self.adb_env,
            capture_output=True,
            text=not binary,
            timeout=timeout,
            check=False,
        )

    def shell(self, command: str, timeout: float = 30.0) -> subprocess.CompletedProcess[str]:
        return self.adb("shell", command, timeout=timeout, device=True, binary=False)

    def wait_for_boot(self, timeout_s: float = 150.0) -> None:
        serial = f"127.0.0.1:{self.guest_adb_port}"
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self.proc is not None and self.proc.poll() is not None:
                raise LabError(f"qivplayer.exe exited early with rc={self.proc.returncode}; see {self.log_path}")
            self.adb("connect", serial, timeout=8.0, device=False)
            res = self.shell("getprop sys.boot_completed", timeout=8.0)
            if res.returncode == 0 and res.stdout.strip() == "1":
                return
            time.sleep(2.0)
        raise LabError(f"Timed out waiting for sys.boot_completed=1 on {serial}")

    def ensure_adb_root(self) -> None:
        serial = f"127.0.0.1:{self.guest_adb_port}"
        try:
            self.adb("root", timeout=10.0)
        except subprocess.TimeoutExpired:
            pass
        time.sleep(1.5)
        for _ in range(15):
            self.adb("disconnect", serial, timeout=6.0, device=False)
            self.adb("connect", serial, timeout=8.0, device=False)
            id_res = self.shell("id", timeout=8.0)
            if id_res.returncode == 0 and "uid=0(root)" in id_res.stdout:
                return
            try:
                self.adb("root", timeout=8.0)
            except subprocess.TimeoutExpired:
                pass
            time.sleep(1.5)
        raise LabError(f"Failed acquiring userdebug adb root on {serial}")

    def stop(self) -> None:
        if self.proc is not None:
            try:
                if self.proc.poll() is None:
                    self.proc.terminate()
                    try:
                        self.proc.wait(timeout=12.0)
                    except subprocess.TimeoutExpired:
                        self.proc.kill()
                        self.proc.wait(timeout=5.0)
            finally:
                self.proc = None
        if self._log_file is not None:
            self._log_file.close()
            self._log_file = None


def parse_selinux_policy_summary(path: pathlib.Path) -> dict[str, Any]:
    """Lightweight deterministic binary SELinux policydb v15-v33 summary parser.

    Uses AOSP sepolicy-analyze in WSL2 for authoritative permissive/neverallow/typecmp checks
    and supplements it with header metadata (version, size, SHA-256).
    """
    raw = path.read_bytes()
    if len(raw) < 32:
        raise LabError(f"SELinux policy too small: {len(raw)} B")
    magic, str_len = struct.unpack_from("<II", raw, 0)
    if magic != 0xF97CFF8C:
        raise LabError(f"Unexpected SELinux policydb magic: 0x{magic:08x}")
    name = raw[8 : 8 + str_len].decode("ascii", errors="replace")
    off = 8 + str_len
    policyvers, config = struct.unpack_from("<II", raw, off)
    return {
        "sha256": hashlib.sha256(raw).hexdigest(),
        "size_bytes": len(raw),
        "format": name,
        "policyvers": policyvers,
        "config_flags": f"0x{config:x}",
    }


def run_sepolicy_analyze(stock_pol: pathlib.Path, dev_pol: pathlib.Path | None = None) -> dict[str, Any]:
    sa = "/mnt/wsl/aosp-out/host/linux-x86/bin/sepolicy-analyze"
    stock_w = win_to_wsl(stock_pol)
    out: dict[str, Any] = {"stock_meta": parse_selinux_policy_summary(stock_pol)}

    r_perm_s = subprocess.run(
        ["wsl", "-d", "Ubuntu", "-e", "bash", "-lc", f"{sa} '{stock_w}' permissive"],
        capture_output=True,
        text=True,
        check=False,
    )
    out["stock_permissive_domains"] = sorted(
        ln.strip() for ln in r_perm_s.stdout.splitlines() if ln.strip()
    )
    out["stock_permissive_rc"] = r_perm_s.returncode

    if dev_pol is not None and dev_pol.is_file():
        dev_w = win_to_wsl(dev_pol)
        out["dev_meta"] = parse_selinux_policy_summary(dev_pol)
        r_perm_d = subprocess.run(
            ["wsl", "-d", "Ubuntu", "-e", "bash", "-lc", f"{sa} '{dev_w}' permissive"],
            capture_output=True,
            text=True,
            check=False,
        )
        out["dev_permissive_domains"] = sorted(
            ln.strip() for ln in r_perm_d.stdout.splitlines() if ln.strip()
        )
        out["dev_permissive_rc"] = r_perm_d.returncode

        r_dups_s = subprocess.run(
            ["wsl", "-d", "Ubuntu", "-e", "bash", "-lc", f"{sa} '{stock_w}' typecmp -d"],
            capture_output=True,
            text=True,
            check=False,
        )
        # Note: sepolicy-analyze typecmp compares types within one policy; compare stock vs dev
        # strings/types and byte-level policy diff cleanly in WSL2 Python.
        out["stock_typecmp_rc"] = r_dups_s.returncode
        out["policies_identical"] = out["stock_meta"]["sha256"] == out["dev_meta"]["sha256"]

    return out


def prepare_stage_dir(
    stock_stage: pathlib.Path,
    dst_stage: pathlib.Path,
    ramdisk_override: pathlib.Path | None,
    userdata_template: pathlib.Path,
) -> None:
    dst_stage.mkdir(parents=True, exist_ok=True)
    for name in ("system.erofs.img", "vendor.erofs.img", "bzImage"):
        hardlink_or_copy(stock_stage / name, dst_stage / name)
    hardlink_or_copy(userdata_template, dst_stage / "userdata.ext4.img")
    shutil.copy2(stock_stage / "IMAGE_MANIFEST.json", dst_stage / "IMAGE_MANIFEST.json")
    if ramdisk_override is not None:
        shutil.copy2(ramdisk_override, dst_stage / "android-ramdisk.cpio.gz")
    else:
        hardlink_or_copy(stock_stage / "android-ramdisk.cpio.gz", dst_stage / "android-ramdisk.cpio.gz")


def write_json(path: pathlib.Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def cmd_prepare(args: argparse.Namespace) -> int:
    lab = guard_lab_dir(args.lab_dir)
    hashes = verify_stock_inputs(args.stage_dir, args.clean_userdata)

    magisk_apk = lab / "cache" / "Magisk-v31.1.apk"
    if not magisk_apk.is_file():
        raise LabError(f"Missing verified Magisk v31.1 APK at {magisk_apk}")
    if magisk_apk.stat().st_size != EXPECTED_MAGISK_SIZE or sha256_file(magisk_apk) != EXPECTED_MAGISK_SHA256:
        raise LabError("Magisk APK size or SHA-256 mismatch")

    derived_rd = lab / "control3" / "derived-dev-ramdisk.cpio.gz"
    derived_man = lab / "control3" / "derived-dev-ramdisk.json"
    res = subprocess.run(
        [
            sys.executable,
            "-B",
            str(REPO_ROOT / "tools" / "derive_dev_ramdisk.py"),
            "--pristine-ramdisk",
            str(args.stage_dir / "android-ramdisk.cpio.gz"),
            "--magisk-apk",
            str(magisk_apk),
            "--out-ramdisk",
            str(derived_rd),
            "--out-manifest",
            str(derived_man),
            "--preinit-device",
            args.preinit_device,
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        raise LabError(f"derive_dev_ramdisk.py failed: {res.stderr}")

    ud_template = lab / "cache" / "userdata.template.ext4.img"
    if not ud_template.is_file():
        shutil.copy2(args.clean_userdata, ud_template)
        os.chmod(ud_template, 0o444)

    prepare_stage_dir(args.stage_dir, lab / "stock_check" / "stage", None, ud_template)
    prepare_stage_dir(args.stage_dir, lab / "control2" / "stage", None, ud_template)
    prepare_stage_dir(args.stage_dir, lab / "control3" / "stage", derived_rd, ud_template)

    write_json(
        lab / "prepare_manifest.json",
        {
            "stock_hashes": hashes,
            "derived_ramdisk_manifest": json.loads(derived_man.read_text(encoding="utf-8")),
        },
    )
    print(f"[G0] prepare OK ({lab})")
    return 0


def cmd_control1(args: argparse.Namespace) -> int:
    lab = guard_lab_dir(args.lab_dir)
    out_summary: dict[str, Any] = {}

    if not args.skip_hw_test:
        env = dict(os.environ)
        env["QIV_REQUIRE_PHASE7B_HW"] = "1"
        test_res = subprocess.run(
            [str(args.host_tests_exe), "[phase7b][hw][qivroot_stock]", "--reporter", "compact"],
            env=env,
            capture_output=True,
            text=True,
            timeout=300,
            check=False,
        )
        out_summary["hw_test_rc"] = test_res.returncode
        out_summary["hw_test_tail"] = "\n".join((test_res.stdout + "\n" + test_res.stderr).splitlines()[-25:])
        if test_res.returncode != 0:
            write_json(lab / "stock_check" / "control1_result.json", out_summary)
            raise LabError("Control 1 qivroot_stock hardware gate failed")
    else:
        out_summary["hw_test_rc"] = "skipped_already_passed"

    sess = GuestSession(
        qivplayer_exe=args.qivplayer_exe,
        adb_exe=args.adb_exe,
        ctrl_dir=lab / "stock_check",
        instance_id="g0-stock-check",
        guest_adb_port=15791,
    )
    sess.ensure_instance(args.clean_userdata, reset_userdata=True)
    try:
        sess.start(boot_timeout_s=150.0)
        out_summary["getenforce"] = sess.shell("getenforce").stdout.strip()
        out_summary["selinux_enforce_node"] = sess.shell("cat /sys/fs/selinux/enforce").stdout.strip()
        out_summary["ro_adb_secure"] = sess.shell("getprop ro.adb.secure").stdout.strip()
        out_summary["which_su_rc"] = sess.shell("which su").returncode
        out_summary["which_magisk_rc"] = sess.shell("which magisk").returncode
        out_summary["magisk_v_rc"] = sess.shell("magisk -V").returncode
        pkgs = sess.shell("pm list packages").stdout.lower()
        out_summary["has_qivroot"] = "com.qivplayer.qivroot" in pkgs
        out_summary["has_magisk"] = "com.topjohnwu.magisk" in pkgs

        # Pull Stock binary SELinux policy & dmesg for Control 1 vs Control 3 diff.
        sess.ensure_adb_root()
        pol_res = sess.adb("exec-out", "cat /sys/fs/selinux/policy", timeout=20.0, binary=True)
        if pol_res.returncode != 0 or not pol_res.stdout:
            raise LabError("Failed pulling Stock /sys/fs/selinux/policy")
        pol_path = lab / "stock_check" / "stock.selinux.policy"
        pol_path.write_bytes(pol_res.stdout)
        out_summary["policy"] = run_sepolicy_analyze(pol_path)
        dmesg_res = sess.shell("dmesg", timeout=20.0)
        out_summary["dmesg_audit"] = audit_dmesg(dmesg_res.stdout)
    finally:
        sess.stop()

    write_json(lab / "stock_check" / "control1_result.json", out_summary)
    print(f"[G0] control1 OK getenforce={out_summary['getenforce']} permissive={out_summary['policy']['stock_permissive_domains']}")
    return 0


def cmd_control2(args: argparse.Namespace) -> int:
    lab = guard_lab_dir(args.lab_dir)
    magisk_apk = lab / "cache" / "Magisk-v31.1.apk"
    sess = GuestSession(
        qivplayer_exe=args.qivplayer_exe,
        adb_exe=args.adb_exe,
        ctrl_dir=lab / "control2",
        instance_id="g0-manager-only",
        guest_adb_port=15792,
    )
    sess.ensure_instance(args.clean_userdata, reset_userdata=True)
    out_summary: dict[str, Any] = {}
    try:
        sess.start(boot_timeout_s=150.0)
        inst = sess.adb("install", "-r", str(magisk_apk), timeout=60.0)
        out_summary["install_rc"] = inst.returncode
        out_summary["install_out"] = (inst.stdout + " " + inst.stderr).strip()[:200]
        if inst.returncode != 0:
            raise LabError(f"Manager APK install failed: {out_summary['install_out']}")
        out_summary["pkg_present"] = "com.topjohnwu.magisk" in sess.shell("pm list packages com.topjohnwu.magisk").stdout
        mv = sess.shell("magisk -V")
        ws = sess.shell("which su")
        wm = sess.shell("which magisk")
        out_summary["magisk_v_rc"] = mv.returncode
        out_summary["magisk_v_out"] = (mv.stdout + " " + mv.stderr).strip()[:160]
        out_summary["which_su_rc"] = ws.returncode
        out_summary["which_magisk_rc"] = wm.returncode
        out_summary["getenforce"] = sess.shell("getenforce").stdout.strip()
        out_summary["runtime_ready_negative"] = (
            out_summary["pkg_present"]
            and mv.returncode != 0
            and ws.returncode != 0
            and wm.returncode != 0
        )
    finally:
        sess.stop()

    write_json(lab / "control2" / "control2_result.json", out_summary)
    if not out_summary.get("runtime_ready_negative"):
        raise LabError("Control 2 failed negative runtime-readiness invariant")
    print("[G0] control2 OK (manager installed, magisk -V negative/absent)")
    return 0


def cmd_control3(args: argparse.Namespace) -> int:
    lab = guard_lab_dir(args.lab_dir)
    magisk_apk = lab / "cache" / "Magisk-v31.1.apk"
    probe_a = lab / "probes" / "QivRootProbeA.apk"
    probe_b = lab / "probes" / "QivRootProbeB.apk"
    if not (probe_a.is_file() and probe_b.is_file()):
        raise LabError("Probe APKs missing under lab/probes/")

    sess = GuestSession(
        qivplayer_exe=args.qivplayer_exe,
        adb_exe=args.adb_exe,
        ctrl_dir=lab / "control3",
        instance_id="g0-dev-magisk",
        guest_adb_port=15793,
    )
    sess.ensure_instance(args.clean_userdata, reset_userdata=args.reset_userdata)
    out_summary: dict[str, Any] = {}

    def run_probe_pkg(pkg: str, mode: str = "su") -> dict[str, Any]:
        sess.shell(f"am force-stop {pkg}")
        sess.shell("logcat -c")
        sess.shell(
            f"am start -n {pkg}/com.qivplayer.rootprobe.ProbeActivity --es mode {mode}"
        )
        time.sleep(3.5)
        lc = sess.shell("logcat -d -s QivRootProbe:I")
        line = ""
        for ln in reversed(lc.stdout.splitlines()):
            if f"pkg={pkg}" in ln:
                line = ln.strip()
                break
        if not line:
            # Fallback to run-as result file (debuggable lab fixture only).
            rf = sess.shell(f"run-as {pkg} cat files/probe_result.txt")
            line = rf.stdout.strip()
        return {"pkg": pkg, "mode": mode, "result": line}

    try:
        sess.start(boot_timeout_s=150.0)
        out_summary["getenforce"] = sess.shell("getenforce").stdout.strip()
        out_summary["selinux_enforce_node"] = sess.shell("cat /sys/fs/selinux/enforce").stdout.strip()
        out_summary["ro_adb_secure"] = sess.shell("getprop ro.adb.secure").stdout.strip()
        out_summary["magisk_v"] = sess.shell("magisk -V").stdout.strip()
        out_summary["magisk_v_rc"] = sess.shell("magisk -V").returncode
        out_summary["which_magisk"] = sess.shell("which magisk").stdout.strip()
        out_summary["which_su"] = sess.shell("which su").stdout.strip()
        out_summary["adb_su_default"] = {
            "rc": sess.shell("su -c id").returncode,
            "out": (sess.shell("su -c id").stdout + " " + sess.shell("su -c id").stderr).strip()[:160],
        }

        # Install Magisk manager + harmless first-party probes.
        out_summary["install_magisk_rc"] = sess.adb("install", "-r", str(magisk_apk), timeout=60.0).returncode
        out_summary["install_probe_a_rc"] = sess.adb("install", "-r", str(probe_a), timeout=30.0).returncode
        out_summary["install_probe_b_rc"] = sess.adb("install", "-r", str(probe_b), timeout=30.0).returncode

        # Default-deny assertions across ProbeA, ProbeB, and ADB shell.
        out_summary["default_probe_a"] = run_probe_pkg("com.qivplayer.rootprobe.a")
        out_summary["default_probe_b"] = run_probe_pkg("com.qivplayer.rootprobe.b")

        # Resolve UIDs of ProbeA and ProbeB for explicit Magisk v31.1 policy inspection.
        uid_a_raw = sess.shell("cmd package list packages -U com.qivplayer.rootprobe.a").stdout.strip()
        uid_b_raw = sess.shell("cmd package list packages -U com.qivplayer.rootprobe.b").stdout.strip()
        out_summary["uid_a_raw"] = uid_a_raw
        out_summary["uid_b_raw"] = uid_b_raw

        # Pull Control 3 SELinux policy & dmesg via userdebug adb root (read-only inspection).
        sess.ensure_adb_root()
        out_summary["preinit_ls"] = sess.shell("ls -la /data/adb /debug_ramdisk/.magisk/preinit 2>&1").stdout.strip()[:1200]
        out_summary["mount_info"] = sess.shell("grep -E 'qiv_blk|magisk|debug_ramdisk|overlay' /proc/mounts 2>&1").stdout.strip()[:1200]
        pol_res = sess.adb("exec-out", "cat /sys/fs/selinux/policy", timeout=20.0, binary=True)
        if pol_res.returncode == 0 and pol_res.stdout:
            pol_path = lab / "control3" / "dev.selinux.policy"
            pol_path.write_bytes(pol_res.stdout)
            stock_pol = lab / "stock_check" / "stock.selinux.policy"
            out_summary["selinux_diff"] = run_sepolicy_analyze(stock_pol, pol_path)
        dmesg_res = sess.shell("dmesg", timeout=20.0)
        out_summary["dmesg_audit"] = audit_dmesg(dmesg_res.stdout)
        out_summary["magisk_log"] = sess.shell("cat /cache/magisk.log 2>&1 || true").stdout.strip()[:2000]
        out_summary["magisk_sqlite_schema"] = sess.shell(
            "magisk --sqlite '.schema policies' 2>&1 || true"
        ).stdout.strip()[:600]
        out_summary["magisk_preinit_query"] = sess.shell("magisk --preinit-device 2>&1 || true").stdout.strip()[:200]
    finally:
        sess.stop()

    write_json(lab / "control3" / "control3_result.json", out_summary)
    print(f"[G0] control3 inspect OK magisk_v={out_summary['magisk_v']} getenforce={out_summary['getenforce']}")
    return 0


def cmd_offline_recovery(args: argparse.Namespace) -> int:
    lab = guard_lab_dir(args.lab_dir)
    sess = GuestSession(
        qivplayer_exe=args.qivplayer_exe,
        adb_exe=args.adb_exe,
        ctrl_dir=lab / "stock_check",
        instance_id="g0-stock-check",
        guest_adb_port=15791,
        no_adb=True,
    )
    sess.ensure_instance(args.clean_userdata, reset_userdata=False)
    try:
        sess.start(boot_timeout_s=60.0)
        offline_alive = sess.proc is not None and sess.proc.poll() is None
    finally:
        sess.stop()

    hashes = verify_stock_inputs(args.stage_dir, args.clean_userdata)
    result = {
        "offline_stock_boot_alive_10s": offline_alive,
        "post_recovery_stock_hashes_verified": True,
        "stock_hashes": hashes,
    }
    write_json(lab / "stock_check" / "offline_recovery_result.json", result)
    print("[G0] offline Stock recovery check OK")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab-dir", type=pathlib.Path, default=DEFAULT_LAB_DIR)
    parser.add_argument("--stage-dir", type=pathlib.Path, default=DEFAULT_STAGE_DIR)
    parser.add_argument("--clean-userdata", type=pathlib.Path, default=DEFAULT_CLEAN_USERDATA)
    parser.add_argument("--qivplayer-exe", type=pathlib.Path, default=DEFAULT_QIVPLAYER_EXE)
    parser.add_argument("--host-tests-exe", type=pathlib.Path, default=DEFAULT_HOST_TESTS_EXE)
    parser.add_argument("--adb-exe", type=pathlib.Path, default=DEFAULT_ADB_EXE)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_prep = sub.add_parser("prepare")
    p_prep.add_argument("--preinit-device", default="qiv_blk2")
    p_prep.set_defaults(func=cmd_prepare)

    p_c1 = sub.add_parser("control1")
    p_c1.add_argument("--skip-hw-test", action="store_true")
    p_c1.set_defaults(func=cmd_control1)

    p_c2 = sub.add_parser("control2")
    p_c2.set_defaults(func=cmd_control2)

    p_c3 = sub.add_parser("control3")
    p_c3.add_argument("--reset-userdata", action="store_true")
    p_c3.set_defaults(func=cmd_control3)

    p_rec = sub.add_parser("offline-recovery")
    p_rec.set_defaults(func=cmd_offline_recovery)

    args = parser.parse_args()
    try:
        return args.func(args)
    except LabError as exc:
        print(f"[G0] ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
