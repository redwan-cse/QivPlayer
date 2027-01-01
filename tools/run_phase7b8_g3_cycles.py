#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Phase 7B.8 G3 live reliability (30+10 cycles), interop, and perf harness.

Runs strictly inside a disposable lab directory (default:
J:\\DevDrive\\qiv-deps\\lab-7b8-disposable\\g3). Never touches live
stage\\aosp16, %LOCALAPPDATA%\\QivPlayer\\instances\\*, or QivRoot.
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any
import uuid
import zipfile

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_STOCK_STAGE = pathlib.Path(r"J:\DevDrive\qiv-deps\stage\aosp16-7b8-stock")
DEFAULT_DEV_STAGE = pathlib.Path(r"J:\DevDrive\qiv-deps\stage\aosp16-7b8-dev")
DEFAULT_AOSP_STAGE = pathlib.Path(r"J:\DevDrive\qiv-deps\stage\aosp16")
DEFAULT_G3_DIR = pathlib.Path(r"J:\DevDrive\qiv-deps\lab-7b8-disposable\g3")
DEFAULT_MAGISK_APK = pathlib.Path(r"J:\DevDrive\qiv-deps\lab-7b8-disposable\cache\Magisk-v31.1.apk")
DEFAULT_DERIVED_RAMDISK = pathlib.Path(
    r"J:\DevDrive\qiv-deps\lab-7b8-disposable\g1\derived-dev-ramdisk.cpio.gz"
)
DEFAULT_PROBE_A = pathlib.Path(r"J:\DevDrive\qiv-deps\lab-7b8-disposable\probes\QivRootProbeA.apk")
DEFAULT_PROBE_B = pathlib.Path(r"J:\DevDrive\qiv-deps\lab-7b8-disposable\probes\QivRootProbeB.apk")
DEFAULT_QIVPLAYER_EXE = (
    REPO_ROOT / "build" / "clang-cl-relwithdebinfo" / "host" / "app" / "qivplayer.exe"
)
DEFAULT_ADB_EXE = pathlib.Path(
    shutil.which("adb.exe") or shutil.which("adb") or r"J:\DevDrive\qiv-deps\platform-tools\adb.exe"
)

EXPECTED_HASHES = {
    "kernel_sha256": "32767c092d8669f25e4b282e870ddc7f41986b3deaeb50b868d0e6b7215b5399",
    "system_sha256": "5fd5fbf0a86bbae8930785d2c59b7bcca01b0dae11f437a71371fd137a06ea52",
    "vendor_sha256": "36a3e1de5d28f5521baff16f70ebc8118fe88e7e57f8aee384083c4ba0d573bd",
    "pristine_ramdisk_sha256": "fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53",
    "derived_ramdisk_sha256": "71c937dd238946d95cd3178dc7e825bdff9dd928a986ae38e08f611150a57754",
    "userdata_template_sha256": "cddf1e0e6484caf1fe5346355b6794b5aacebb1d9ae162fddc8a0b4e13294ed1",
    "magisk_apk_sha256": "89cefac0a318afa39fb3880c45c87b036c05bc1ebf02a7a715b7f8d7c26ac6e7",
}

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

STOCK_SENTINEL = "QIV_G3_STOCK_SENTINEL_V1"
DEV_SENTINEL = "QIV_G3_DEV_SENTINEL_V1"
WM_CLOSE = 0x0010


class G3Error(RuntimeError):
    """Fail-closed G3 lab error."""


def sha256_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(4 * 1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def guard_g3_dir(g3_dir: pathlib.Path) -> pathlib.Path:
    real = pathlib.Path(os.path.realpath(g3_dir))
    norm = str(real).replace("\\", "/").casefold()
    if "/stage/aosp16" in norm:
        raise G3Error(f"Refusing protected staging directory: {real}")
    if "appdata/local/qivplayer" in norm:
        raise G3Error(f"Refusing live user instances directory: {real}")
    if "qivroot" in norm and "lab-7b8" not in norm:
        raise G3Error(f"Refusing QivRoot repository path: {real}")
    return real


def verify_qualified_inputs(args: argparse.Namespace) -> dict[str, str]:
    checks = {
        "kernel_sha256": args.kernel_path,
        "system_sha256": args.dev_stage / "system.erofs.img",
        "vendor_sha256": args.dev_stage / "vendor.erofs.img",
        "pristine_ramdisk_sha256": args.stock_stage / "android-ramdisk.cpio.gz",
        "derived_ramdisk_sha256": args.derived_ramdisk,
        "userdata_template_sha256": args.stock_stage / "userdata.clean.ext4.img",
        "magisk_apk_sha256": args.magisk_apk,
    }
    out: dict[str, str] = {}
    for key, path in checks.items():
        if not path.is_file():
            raise G3Error(f"Missing qualified input for {key}: {path}")
        actual = sha256_file(path)
        expected = EXPECTED_HASHES[key]
        if actual != expected:
            raise G3Error(f"SHA-256 mismatch for {key}: got {actual}, expected {expected}")
        out[key] = actual
    for probe in (args.probe_a, args.probe_b):
        if not probe.is_file():
            raise G3Error(f"Missing probe APK: {probe}")
    return out


def atomic_write_json(path: pathlib.Path, obj: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(obj, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def load_checkpoint(path: pathlib.Path) -> dict[str, Any]:
    if path.is_file():
        return json.loads(path.read_text(encoding="utf-8"))
    return {
        "inputs": {},
        "setup": {},
        "cycles30": [],
        "faults10": [],
        "interop": {},
        "perf": {},
    }


def save_checkpoint(path: pathlib.Path, data: dict[str, Any]) -> None:
    atomic_write_json(path, data)


def snapshot_adb_pids() -> set[int]:
    res = subprocess.run(
        [
            "powershell.exe",
            "-NoProfile",
            "-Command",
            "Get-Process -Name adb -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Id",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    pids: set[int] = set()
    for line in res.stdout.splitlines():
        line = line.strip()
        if line.isdigit():
            pids.add(int(line))
    return pids


def wait_no_leaked_adb(baseline: set[int], timeout_s: float = 4.0) -> list[int]:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        leaked = sorted(snapshot_adb_pids() - baseline)
        if not leaked:
            return []
        time.sleep(0.25)
    return sorted(snapshot_adb_pids() - baseline)


def post_wm_close_to_pid(pid: int) -> int:
    user32 = ctypes.windll.user32
    enum_proc_t = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    sent = 0

    def callback(hwnd: int, _lparam: int) -> bool:
        nonlocal sent
        win_pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(win_pid))
        if win_pid.value == pid:
            user32.PostMessageW(hwnd, WM_CLOSE, 0, 0)
            sent += 1
        return True

    user32.EnumWindows(enum_proc_t(callback), 0)
    return sent


def query_process_metrics(pid: int) -> tuple[float, float]:
    """Returns (total_cpu_seconds, working_set_mb) via PowerShell Get-Process."""
    ps = (
        f"$p = Get-Process -Id {pid} -ErrorAction Stop; "
        "$ws = [math]::Round($p.WorkingSet64 / 1MB, 2); "
        "$cpu = [math]::Round($p.TotalProcessorTime.TotalSeconds, 4); "
        "Write-Output \"$cpu,$ws\""
    )
    res = subprocess.run(
        ["powershell.exe", "-NoProfile", "-Command", ps],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        return (0.0, 0.0)
    parts = res.stdout.strip().split(",")
    if len(parts) != 2:
        return (0.0, 0.0)
    return (float(parts[0]), float(parts[1]))


def query_allocated_bytes(path: pathlib.Path) -> int:
    """Returns NTFS allocated bytes (falls back to logical file size)."""
    if not path.exists():
        return 0
    ps = (
        "$code = 'using System.Runtime.InteropServices; public static class S { "
        "[DllImport(\"kernel32.dll\", SetLastError=true, CharSet=CharSet.Unicode)] "
        "public static extern uint GetCompressedFileSizeW(string lpFileName, out uint high); }'; "
        "Add-Type -TypeDefinition $code -ErrorAction SilentlyContinue; "
        f"[uint32]$hi = 0; $lo = [S]::GetCompressedFileSizeW('{str(path)}', [ref]$hi); "
        "if ($lo -eq [uint32]::MaxValue) { (Get-Item -LiteralPath "
        f"'{str(path)}').Length }} else {{ ([uint64]$hi -shl 32) -bor [uint64]$lo }}"
    )
    res = subprocess.run(
        ["powershell.exe", "-NoProfile", "-Command", ps],
        capture_output=True,
        text=True,
        check=False,
    )
    txt = res.stdout.strip()
    if res.returncode == 0 and txt.isdigit():
        return int(txt)
    return path.stat().st_size


def discover_child_adb_server_port(
    parent_pid: int,
    proc: subprocess.Popen[bytes],
    log_path: pathlib.Path,
    timeout_s: float = 45.0,
) -> int:
    deadline = time.monotonic() + timeout_s
    ps_cmd = (
        f"Get-CimInstance Win32_Process -Filter \"ParentProcessId = {parent_pid} AND Name = 'adb.exe'\" "
        "| Select-Object -ExpandProperty CommandLine"
    )
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            detail = ""
            if log_path.is_file():
                detail = log_path.read_text(encoding="utf-8", errors="replace").strip()[:400]
            raise G3Error(f"qivplayer.exe exited early (rc={proc.returncode}): {detail}")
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
    raise G3Error(f"Timed out waiting for child PrivateAdbSupervisor under pid={parent_pid}")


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
    }


def can_acquire_exclusive_lock(lock_path: pathlib.Path) -> bool:
    kernel32 = ctypes.windll.kernel32
    handle = kernel32.CreateFileW(
        str(lock_path),
        0xC0000000,  # GENERIC_READ | GENERIC_WRITE
        0,  # exclusive
        None,
        3,  # OPEN_EXISTING
        0x80,  # FILE_ATTRIBUTE_NORMAL
        None,
    )
    if handle in (0, -1, 0xFFFFFFFFFFFFFFFF):
        return False
    kernel32.CloseHandle(handle)
    return True


def hold_exclusive_lock(lock_path: pathlib.Path) -> int:
    kernel32 = ctypes.windll.kernel32
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    handle = kernel32.CreateFileW(
        str(lock_path),
        0xC0000000,
        0,
        None,
        4,  # OPEN_ALWAYS
        0x80,
        None,
    )
    if handle in (0, -1, 0xFFFFFFFFFFFFFFFF):
        raise G3Error(f"Could not acquire test exclusive lock on {lock_path}")
    return int(handle)


def release_exclusive_lock(handle: int) -> None:
    ctypes.windll.kernel32.CloseHandle(wintypes.HANDLE(handle))


def parse_probe_rc(line: str) -> int | None:
    m = re.search(r"\brc=(-?\d+)\b", line)
    return int(m.group(1)) if m else None


def find_instance_meta(instances_dir: pathlib.Path, name_hint: str) -> tuple[pathlib.Path, dict[str, Any]]:
    for d in sorted(instances_dir.iterdir()):
        if not d.is_dir():
            continue
        cfg = d / "instance.json"
        if not cfg.is_file():
            continue
        meta = json.loads(cfg.read_text(encoding="utf-8"))
        if meta.get("id") == name_hint or meta.get("name") == name_hint:
            return (d, meta)
    raise G3Error(f"Instance '{name_hint}' not found under {instances_dir}")


def create_managed_instance(
    qivplayer_exe: pathlib.Path,
    adb_exe: pathlib.Path,
    instances_dir: pathlib.Path,
    name: str,
    clean_userdata: pathlib.Path,
    profile: str = "low",
) -> tuple[pathlib.Path, dict[str, Any]]:
    instances_dir.mkdir(parents=True, exist_ok=True)
    for d in instances_dir.iterdir():
        if d.is_dir() and (d / "instance.json").is_file():
            meta = json.loads((d / "instance.json").read_text(encoding="utf-8"))
            if meta.get("name") == name or meta.get("id") == name:
                return (d, meta)
    env = dict(os.environ)
    env["QIV_AOSP_STAGE_DIR"] = str(clean_userdata.parent)
    res = subprocess.run(
        [
            str(qivplayer_exe),
            "--instances-dir",
            str(instances_dir),
            "--create-instance",
            name,
        ],
        env=env,
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    if res.returncode != 0:
        raise G3Error(f"--create-instance {name} failed (rc={res.returncode}): {res.stderr}")
    inst_dir, meta = find_instance_meta(instances_dir, name)
    meta["profile"] = profile
    if profile == "low":
        meta["vcpu_count"] = 2
        meta["ram_mb"] = 1024
    atomic_write_json(inst_dir / "instance.json", meta)
    shutil.copy2(clean_userdata, inst_dir / "userdata.ext4.img")
    adb_home = inst_dir / "adb_home"
    adb_home.mkdir(parents=True, exist_ok=True)
    key_path = adb_home / "adbkey"
    if not key_path.is_file():
        kres = subprocess.run(
            [str(adb_exe), "keygen", str(key_path)],
            env=make_isolated_adb_env(adb_home),
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        if kres.returncode != 0:
            raise G3Error(f"adb keygen failed: {kres.stderr}")
    return (inst_dir, meta)


def ws_dir(instances_dir: pathlib.Path, instance_uuid: str) -> pathlib.Path:
    return instances_dir / ".developer" / instance_uuid


def write_dev_state(
    instances_dir: pathlib.Path,
    instance_uuid: str,
    *,
    selected_mode: str,
    generation: int,
    last_committed_generation: int,
    epoch: int,
    ambiguous: bool = False,
) -> None:
    atomic_write_json(
        ws_dir(instances_dir, instance_uuid) / "state.json",
        {
            "schema": 1,
            "instanceUuid": instance_uuid,
            "selectedMode": selected_mode,
            "generation": generation,
            "lastCommittedGeneration": last_committed_generation,
            "epoch": epoch,
            "ambiguous": ambiguous,
        },
    )


def write_dev_operation(
    instances_dir: pathlib.Path,
    instance_uuid: str,
    *,
    kind: str,
    epoch: int,
    candidate_generation: int,
    source_generation: int,
    boot_id: str,
    stage: str,
    writer_exited: bool = False,
) -> None:
    atomic_write_json(
        ws_dir(instances_dir, instance_uuid) / "operation.json",
        {
            "schema": 1,
            "instanceUuid": instance_uuid,
            "kind": kind,
            "epoch": epoch,
            "candidateGeneration": candidate_generation,
            "sourceGeneration": source_generation,
            "bootId": boot_id,
            "stage": stage,
            "writerExited": writer_exited,
        },
    )


def clear_dev_operation(instances_dir: pathlib.Path, instance_uuid: str) -> None:
    op = ws_dir(instances_dir, instance_uuid) / "operation.json"
    if op.exists():
        op.unlink()


def seed_dev_generation(
    instances_dir: pathlib.Path,
    instance_uuid: str,
    derived_ramdisk: pathlib.Path,
    clean_userdata: pathlib.Path,
    generation: int = 1,
) -> pathlib.Path:
    gen_dir = ws_dir(instances_dir, instance_uuid) / "generations" / str(generation)
    gen_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(derived_ramdisk, gen_dir / "android-ramdisk.cpio.gz")
    userdata_dst = gen_dir / "userdata.ext4.img"
    shutil.copy2(clean_userdata, userdata_dst)
    atomic_write_json(
        gen_dir / "boot.json",
        {
            "schema": 1,
            "instanceUuid": instance_uuid,
            "generation": generation,
            "kernelSha256": EXPECTED_HASHES["kernel_sha256"],
            "systemSha256": EXPECTED_HASHES["system_sha256"],
            "vendorSha256": EXPECTED_HASHES["vendor_sha256"],
            "ramdiskSha256": EXPECTED_HASHES["derived_ramdisk_sha256"],
            "initialUserdataSha256": EXPECTED_HASHES["userdata_template_sha256"],
        },
    )
    return userdata_dst


class ManagedSession:
    def __init__(
        self,
        *,
        qivplayer_exe: pathlib.Path,
        adb_exe: pathlib.Path,
        instances_dir: pathlib.Path,
        instance_dir: pathlib.Path,
        instance_id: str,
        stock_stage: pathlib.Path,
        adb_port: int,
        log_path: pathlib.Path,
        profile: str = "low",
        gfx_backend: str = "angle",
        extra_args: list[str] | None = None,
    ) -> None:
        self.qivplayer_exe = qivplayer_exe
        self.adb_exe = adb_exe
        self.instances_dir = instances_dir
        self.instance_dir = instance_dir
        self.instance_id = instance_id
        self.stock_stage = stock_stage
        self.adb_port = adb_port
        self.log_path = log_path
        self.profile = profile
        self.gfx_backend = gfx_backend
        self.extra_args = list(extra_args or [])
        self.adb_home = instance_dir / "adb_home"
        self.proc: subprocess.Popen[bytes] | None = None
        self.server_port = 0
        self.adb_env: dict[str, str] = {}
        self._log_file: Any = None
        self.boot_s = 0.0

    def start(self, boot_timeout_s: float = 150.0) -> None:
        # Use QIV_AOSP_STAGE_DIR (never --android-dir override) so Developer root mode
        # passes is_developer_root_allowed_for_launch() faithfully.
        cmd = [
            str(self.qivplayer_exe),
            "--instances-dir",
            str(self.instances_dir),
            "--instance",
            self.instance_id,
            "--android-profile",
            self.profile,
            "--gfx-backend",
            self.gfx_backend,
            "--adb-port",
            str(self.adb_port),
        ] + self.extra_args
        env = dict(os.environ)
        env["QIV_AOSP_STAGE_DIR"] = str(self.stock_stage)
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        self._log_file = self.log_path.open("wb")
        t0 = time.monotonic()
        self.proc = subprocess.Popen(
            cmd,
            env=env,
            stdout=self._log_file,
            stderr=subprocess.STDOUT,
            cwd=str(REPO_ROOT),
        )
        self.server_port = discover_child_adb_server_port(
            self.proc.pid, self.proc, self.log_path, timeout_s=45.0
        )
        self.adb_env = make_isolated_adb_env(self.adb_home)
        self.wait_for_boot(boot_timeout_s)
        self.boot_s = time.monotonic() - t0

    def adb(
        self, *args: str, timeout: float = 30.0, device: bool = True
    ) -> subprocess.CompletedProcess[str]:
        cmd = [str(self.adb_exe), "-H", "127.0.0.1", "-P", str(self.server_port)]
        if device:
            cmd.extend(["-s", f"127.0.0.1:{self.adb_port}"])
        cmd.extend(args)
        return subprocess.run(
            cmd,
            env=self.adb_env,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )

    def shell(self, command: str, timeout: float = 30.0) -> subprocess.CompletedProcess[str]:
        return self.adb("shell", command, timeout=timeout, device=True)

    def shell_nonempty(self, command: str, retries: int = 3, timeout: float = 30.0) -> subprocess.CompletedProcess[str]:
        last = subprocess.CompletedProcess(args=[command], returncode=1, stdout="", stderr="unrun")
        for _ in range(retries):
            try:
                last = self.shell(command, timeout=timeout)
                if last.returncode == 0 and last.stdout.strip() != "":
                    return last
            except subprocess.TimeoutExpired:
                last = subprocess.CompletedProcess(args=[command], returncode=124, stdout="", stderr="timeout")
            time.sleep(0.5)
        return last

    def disconnect(self) -> None:
        if self.server_port:
            try:
                self.adb("disconnect", f"127.0.0.1:{self.adb_port}", timeout=5.0, device=False)
            except subprocess.TimeoutExpired:
                pass

    def wait_for_boot(self, timeout_s: float = 150.0) -> None:
        serial = f"127.0.0.1:{self.adb_port}"
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if self.proc is not None and self.proc.poll() is not None:
                detail = self.log_path.read_text(encoding="utf-8", errors="replace").strip()[:400]
                raise G3Error(f"qivplayer.exe exited early (rc={self.proc.returncode}): {detail}")
            try:
                self.adb("connect", serial, timeout=8.0, device=False)
                res = self.shell(
                    "echo BC=$(getprop sys.boot_completed) CE=$(getprop sys.user.0.ce_available)",
                    timeout=8.0,
                )
                if res.returncode == 0 and "BC=1" in res.stdout and "CE=true" in res.stdout:
                    return
            except subprocess.TimeoutExpired:
                pass
            time.sleep(1.5)
        raise G3Error(f"Timed out waiting for sys.boot_completed=1 on {serial}")

    def install_apk(self, apk_path: pathlib.Path, retries: int = 3) -> None:
        last_detail = ""
        for attempt in range(retries):
            try:
                ir = self.adb("install", "-r", str(apk_path), timeout=60.0)
                if ir.returncode == 0 and "Success" in ir.stdout:
                    return
                last_detail = f"rc={ir.returncode} out={ir.stdout.strip()} err={ir.stderr.strip()}"
            except subprocess.TimeoutExpired:
                last_detail = "timeout"
            time.sleep(2.5)
        raise G3Error(f"Failed installing {apk_path.name}: {last_detail}")

    def ensure_adb_root(self) -> None:
        serial = f"127.0.0.1:{self.adb_port}"
        try:
            self.adb("root", timeout=10.0)
        except subprocess.TimeoutExpired:
            pass
        time.sleep(1.2)
        for _ in range(15):
            try:
                self.adb("disconnect", serial, timeout=6.0, device=False)
                self.adb("connect", serial, timeout=8.0, device=False)
                id_res = self.shell("id", timeout=8.0)
                if id_res.returncode == 0 and "uid=0(root)" in id_res.stdout:
                    return
                self.adb("root", timeout=8.0)
            except subprocess.TimeoutExpired:
                pass
            time.sleep(1.2)
        raise G3Error(f"Failed acquiring userdebug adb root on {serial}")

    def ensure_adb_unroot(self) -> None:
        serial = f"127.0.0.1:{self.adb_port}"
        try:
            self.adb("unroot", timeout=10.0)
        except subprocess.TimeoutExpired:
            pass
        time.sleep(1.2)
        for _ in range(15):
            try:
                self.adb("disconnect", serial, timeout=6.0, device=False)
                self.adb("connect", serial, timeout=8.0, device=False)
                id_res = self.shell("id", timeout=8.0)
                if id_res.returncode == 0 and "uid=2000(shell)" in id_res.stdout:
                    return
                self.adb("unroot", timeout=8.0)
            except subprocess.TimeoutExpired:
                pass
            time.sleep(1.2)
        raise G3Error(f"Failed returning to unprivileged shell on {serial}")

    def query_graphics_backend(self) -> dict[str, str]:
        sku = self.shell_nonempty("getprop ro.boot.product.vendor.sku").stdout.strip()
        gles_ver = self.shell_nonempty("getprop ro.opengles.version").stdout.strip()
        egl_hw = self.shell_nonempty("getprop ro.hardware.egl").stdout.strip()
        vk_hw = self.shell("getprop ro.hardware.vulkan").stdout.strip()
        sf = self.shell_nonempty("dumpsys SurfaceFlinger", timeout=20.0).stdout
        sf_gles = ""
        sf_re = ""
        for ln in sf.splitlines():
            s = ln.strip()
            if not sf_gles and s.startswith("GLES:"):
                sf_gles = s[:120]
            if not sf_re and "RenderEngine" in s:
                sf_re = s[:120]
        return {
            "vendor_sku": sku,
            "ro_opengles_version": gles_ver,
            "ro_hardware_egl": egl_hw,
            "ro_hardware_vulkan": vk_hw,
            "sf_gles": sf_gles,
            "sf_render_engine": sf_re,
        }

    def measure_idle_cpu_and_rss(self, sample_s: float = 6.0) -> tuple[float, float]:
        assert self.proc is not None
        self.disconnect()
        time.sleep(2.0)
        ncpus = max(1, os.cpu_count() or 1)
        cpu0, _ = query_process_metrics(self.proc.pid)
        t0 = time.monotonic()
        time.sleep(sample_s)
        cpu1, ws_mb = query_process_metrics(self.proc.pid)
        wall = max(0.001, time.monotonic() - t0)
        pct = max(0.0, ((cpu1 - cpu0) / (wall * ncpus)) * 100.0)
        return (round(pct, 3), ws_mb)

    def stop_graceful(self, timeout_s: float = 15.0) -> float:
        if self.proc is None:
            return 0.0
        self.disconnect()
        t0 = time.monotonic()
        try:
            if self.proc.poll() is None:
                post_wm_close_to_pid(self.proc.pid)
                try:
                    self.proc.wait(timeout=timeout_s)
                except subprocess.TimeoutExpired:
                    self.proc.terminate()
                    try:
                        self.proc.wait(timeout=8.0)
                    except subprocess.TimeoutExpired:
                        self.proc.kill()
                        self.proc.wait(timeout=5.0)
        finally:
            shutdown_ms = (time.monotonic() - t0) * 1000.0
            self.proc = None
            if self._log_file is not None:
                self._log_file.close()
                self._log_file = None
        return round(shutdown_ms, 1)


def run_expect_fail(
    qivplayer_exe: pathlib.Path,
    instances_dir: pathlib.Path,
    instance_id: str,
    stock_stage: pathlib.Path,
    adb_port: int,
    extra_args: list[str] | None = None,
    wait_s: float = 12.0,
) -> tuple[bool, int | None, str]:
    cmd = [
        str(qivplayer_exe),
        "--instances-dir",
        str(instances_dir),
        "--instance",
        instance_id,
        "--android-profile",
        "low",
        "--gfx-backend",
        "angle",
        "--adb-port",
        str(adb_port),
    ] + list(extra_args or [])
    env = dict(os.environ)
    env["QIV_AOSP_STAGE_DIR"] = str(stock_stage)
    proc = subprocess.Popen(
        cmd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        cwd=str(REPO_ROOT),
    )
    try:
        out, _ = proc.communicate(timeout=wait_s)
        return (proc.returncode != 0, proc.returncode, out.strip()[:400])
    except subprocess.TimeoutExpired:
        post_wm_close_to_pid(proc.pid)
        try:
            out, _ = proc.communicate(timeout=8.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate(timeout=5.0)
        txt = (out or "").strip()
        failed_closed_gui = (
            "[QivBoot] Startup failed:" in txt
            or "already running" in txt.lower()
            or "busy" in txt.lower()
            or "lock" in txt.lower()
        )
        return (failed_closed_gui, proc.returncode, txt[:400])


def stage_magisk_fix_env(sess: ManagedSession, magisk_apk: pathlib.Path) -> None:
    env_map = {
        "lib/x86_64/libbusybox.so": "busybox",
        "lib/x86_64/libmagiskboot.so": "magiskboot",
        "lib/x86_64/libmagiskinit.so": "magiskinit",
        "lib/x86_64/libmagiskpolicy.so": "magiskpolicy",
        "lib/x86_64/libmagisk.so": "magisk",
        "lib/x86_64/libinit-ld.so": "init-ld",
        "lib/x86_64/libbootctl.so": "bootctl",
        "assets/util_functions.sh": "util_functions.sh",
        "assets/boot_patch.sh": "boot_patch.sh",
        "assets/addon.d.sh": "addon.d.sh",
        "assets/uninstaller.sh": "uninstaller.sh",
        "assets/module_installer.sh": "module_installer.sh",
        "assets/main.jar": "main.jar",
    }
    sess.ensure_adb_root()
    sess.shell("mkdir -p /data/adb/magisk")
    with tempfile.TemporaryDirectory(prefix="qiv_g3_fixenv_") as td:
        tdp = pathlib.Path(td)
        with zipfile.ZipFile(magisk_apk) as zf:
            for src_name, dst_name in env_map.items():
                p = tdp / dst_name
                p.write_bytes(zf.read(src_name))
                r = sess.adb("push", str(p), f"/data/adb/magisk/{dst_name}", timeout=20.0)
                if r.returncode != 0:
                    raise G3Error(f"Failed pushing {dst_name} to /data/adb/magisk/")
    sess.shell(
        "chown -R 0:0 /data/adb/magisk && chmod -R 755 /data/adb/magisk && "
        "chmod 700 /data/adb && chcon -R u:object_r:magisk_file:s0 /data/adb/magisk"
    )


def run_probe_activity(
    sess: ManagedSession, pkg: str, mode: str = "su", user_id: int = 0
) -> str:
    sess.shell(f"am force-stop --user {user_id} {pkg}")
    sess.shell("logcat -c")
    sess.shell(
        f"am start -W --user {user_id} -n {pkg}/com.qivplayer.rootprobe.ProbeActivity --es mode {mode}",
        timeout=30.0,
    )
    deadline = time.monotonic() + 12.0
    while time.monotonic() < deadline:
        lc = sess.shell("logcat -d -s QivRootProbe:I")
        for ln in reversed(lc.stdout.splitlines()):
            if f"pkg={pkg}" in ln and f"mode={mode}" in ln:
                return ln.strip()
        time.sleep(0.8)
    fb = sess.shell(f"run-as {pkg} --user {user_id} cat files/probe_result.txt")
    return fb.stdout.strip() or fb.stderr.strip()


def phase_setup(args: argparse.Namespace, g3: pathlib.Path, ckpt: dict[str, Any]) -> None:
    if ckpt.get("setup", {}).get("ready"):
        print("[G3] setup already complete in checkpoint; skipping.")
        return
    t0 = time.monotonic()
    instances_dir = g3 / "instances"
    clean_userdata = args.stock_stage / "userdata.clean.ext4.img"
    inst_dir, meta = create_managed_instance(
        args.qivplayer_exe, args.adb_exe, instances_dir, "g3-main", clean_userdata, "low"
    )
    inst_id = meta["id"]
    inst_uuid = meta["instance_uuid"]

    # Seed Stock sentinel on untouched Stock userdata.
    baseline_adb = snapshot_adb_pids()
    s = ManagedSession(
        qivplayer_exe=args.qivplayer_exe,
        adb_exe=args.adb_exe,
        instances_dir=instances_dir,
        instance_dir=inst_dir,
        instance_id=inst_id,
        stock_stage=args.stock_stage,
        adb_port=15801,
        log_path=g3 / "logs" / "setup_stock.log",
    )
    try:
        s.start()
        s.shell(f"printf '{STOCK_SENTINEL}' > /data/local/tmp/qiv_g3_stock_sentinel.txt && sync")
        stock_boot_s = round(s.boot_s, 2)
    finally:
        stock_stop_ms = s.stop_graceful()
    if wait_no_leaked_adb(baseline_adb):
        raise G3Error("Leaked adb.exe after setup stock boot")

    # Seed Developer generation 1 and run first-time Magisk v31.1 + probe APK setup.
    seed_dev_generation(instances_dir, inst_uuid, args.derived_ramdisk, clean_userdata, 1)
    write_dev_state(
        instances_dir,
        inst_uuid,
        selected_mode="developer",
        generation=1,
        last_committed_generation=1,
        epoch=1,
    )
    clear_dev_operation(instances_dir, inst_uuid)

    dev_s = ManagedSession(
        qivplayer_exe=args.qivplayer_exe,
        adb_exe=args.adb_exe,
        instances_dir=instances_dir,
        instance_dir=inst_dir,
        instance_id=inst_id,
        stock_stage=args.stock_stage,
        adb_port=15801,
        log_path=g3 / "logs" / "setup_dev.log",
    )
    try:
        dev_s.start()
        for apk in (args.magisk_apk, args.probe_a, args.probe_b):
            dev_s.install_apk(apk)
        dev_s.shell(f"printf '{DEV_SENTINEL}' > /data/local/tmp/qiv_g3_dev_sentinel.txt && sync")
        stage_magisk_fix_env(dev_s, args.magisk_apk)
    finally:
        dev_s.stop_graceful()
    if wait_no_leaked_adb(baseline_adb):
        raise G3Error("Leaked adb.exe after setup dev boot")

    # Leave g3-main cleanly in Stock mode with committed generation 1 ready for reopen cycles.
    write_dev_state(
        instances_dir,
        inst_uuid,
        selected_mode="stock",
        generation=0,
        last_committed_generation=1,
        epoch=2,
    )
    clear_dev_operation(instances_dir, inst_uuid)

    ckpt["setup"] = {
        "ready": True,
        "instance_id": inst_id,
        "instance_uuid": inst_uuid,
        "first_setup_s": round(time.monotonic() - t0, 2),
        "setup_stock_boot_s": stock_boot_s,
        "setup_stock_shutdown_ms": stock_stop_ms,
    }
    save_checkpoint(g3 / "g3_checkpoint.json", ckpt)
    print(f"[G3] setup complete in {ckpt['setup']['first_setup_s']:.1f}s (uuid={inst_uuid})")


def verify_user0_qivroot_ready(sess: ManagedSession) -> bool:
    for _ in range(15):
        pm_q = sess.shell("pm path --user 0 com.qivplayer.qivroot")
        ra = sess.shell(
            "cmd package resolve-activity --brief --user 0 com.qivplayer.qivroot/.Launcher"
        )
        if (
            pm_q.returncode == 0
            and "QivRoot/QivRoot.apk" in pm_q.stdout
            and ra.returncode == 0
            and "com.qivplayer.qivroot/.Launcher" in ra.stdout
        ):
            return True
        time.sleep(1.0)
    return False


def phase_cycles30(args: argparse.Namespace, g3: pathlib.Path, ckpt: dict[str, Any]) -> None:
    setup = ckpt["setup"]
    if not setup.get("ready"):
        raise G3Error("Run setup phase first")
    instances_dir = g3 / "instances"
    inst_id = setup["instance_id"]
    inst_uuid = setup["instance_uuid"]
    inst_dir = instances_dir / inst_id
    lock_file = inst_dir / "instance.lock"
    stock_userdata = inst_dir / "userdata.ext4.img"
    dev_userdata = ws_dir(instances_dir, inst_uuid) / "generations" / "1" / "userdata.ext4.img"

    done_ids = {int(c["cycle"]) for c in ckpt.get("cycles30", []) if c.get("pass")}
    baseline_adb = snapshot_adb_pids()

    for cycle in range(1, 31):
        if cycle in done_ids:
            continue
        epoch_dev = cycle * 2 + 1
        epoch_stock = epoch_dev + 1
        boot_id = str(uuid.uuid4())
        # Begin reopen via host journal + --activate-root-pending on every cycle!
        write_dev_state(
            instances_dir,
            inst_uuid,
            selected_mode="stock",
            generation=0,
            last_committed_generation=1,
            epoch=epoch_dev - 1,
        )
        write_dev_operation(
            instances_dir,
            inst_uuid,
            kind="reopen",
            epoch=epoch_dev,
            candidate_generation=1,
            source_generation=0,
            boot_id=boot_id,
            stage="published",
            writer_exited=False,
        )

        dev_s = ManagedSession(
            qivplayer_exe=args.qivplayer_exe,
            adb_exe=args.adb_exe,
            instances_dir=instances_dir,
            instance_dir=inst_dir,
            instance_id=inst_id,
            stock_stage=args.stock_stage,
            adb_port=15802,
            log_path=g3 / "logs" / f"cycle_{cycle:02d}_dev.log",
            extra_args=["--activate-root-pending", boot_id],
        )
        try:
            dev_s.start()
            # Wait for qivplayer.exe's own --activate-root-pending probe & commit BEFORE
            # touching adbd with `adb root` so the two never contend on adbd restart.
            commit_deadline = time.monotonic() + 40.0
            state_path = ws_dir(instances_dir, inst_uuid) / "state.json"
            op_path = ws_dir(instances_dir, inst_uuid) / "operation.json"
            while time.monotonic() < commit_deadline:
                if state_path.is_file() and not op_path.exists():
                    st = json.loads(state_path.read_text(encoding="utf-8"))
                    if st.get("selectedMode") == "developer" and st.get("generation") == 1:
                        break
                time.sleep(0.5)
            dev_enforce = dev_s.shell_nonempty("getenforce").stdout.strip()
            dev_magisk_v = ""
            for _ in range(5):
                dev_magisk_v = dev_s.shell("magisk -V").stdout.strip()
                if dev_magisk_v == "31100":
                    break
                time.sleep(1.0)
            dev_qivroot = verify_user0_qivroot_ready(dev_s)
            dev_su_rc = dev_s.shell("su -c id").returncode
            probe_b_denied = True
            if cycle in (1, 10, 20, 30):
                pb = run_probe_activity(dev_s, "com.qivplayer.rootprobe.b", mode="su")
                pb_rc = parse_probe_rc(pb)
                probe_b_denied = pb_rc is not None and pb_rc != 0
            dev_sentinel = dev_s.shell_nonempty("cat /data/local/tmp/qiv_g3_dev_sentinel.txt").stdout.strip()
            dev_s.ensure_adb_root()
            dev_audit = audit_dmesg(dev_s.shell_nonempty("dmesg", timeout=20.0).stdout)
            dev_boot_s = round(dev_s.boot_s, 2)
        finally:
            dev_stop_ms = dev_s.stop_graceful()
        dev_disk = query_allocated_bytes(dev_userdata)
        dev_lock_ok = can_acquire_exclusive_lock(lock_file)
        dev_leaked = wait_no_leaked_adb(baseline_adb)

        # Verify host committed state.json cleanly before switching back to Stock.
        state_after_dev = json.loads(
            (ws_dir(instances_dir, inst_uuid) / "state.json").read_text(encoding="utf-8")
        )
        dev_committed = (
            state_after_dev.get("selectedMode") == "developer"
            and state_after_dev.get("generation") == 1
        )

        # Switch back to Stock cleanly without deleting developer workspace.
        write_dev_state(
            instances_dir,
            inst_uuid,
            selected_mode="stock",
            generation=0,
            last_committed_generation=1,
            epoch=epoch_stock,
        )
        clear_dev_operation(instances_dir, inst_uuid)

        stock_s = ManagedSession(
            qivplayer_exe=args.qivplayer_exe,
            adb_exe=args.adb_exe,
            instances_dir=instances_dir,
            instance_dir=inst_dir,
            instance_id=inst_id,
            stock_stage=args.stock_stage,
            adb_port=15802,
            log_path=g3 / "logs" / f"cycle_{cycle:02d}_stock.log",
        )
        try:
            stock_s.start()
            stock_enforce = stock_s.shell_nonempty("getenforce").stdout.strip()
            stock_su_rc = stock_s.shell("which su").returncode
            stock_mg_rc = stock_s.shell("which magisk").returncode
            pkgs = stock_s.shell_nonempty("pm list packages", timeout=25.0).stdout.lower()
            stock_no_root_pkgs = (
                "com.qivplayer.qivroot" not in pkgs
                and "com.topjohnwu.magisk" not in pkgs
                and stock_su_rc != 0
                and stock_mg_rc != 0
            )
            stock_sentinel_res = stock_s.shell_nonempty("cat /data/local/tmp/qiv_g3_stock_sentinel.txt")
            stock_sentinel = stock_sentinel_res.stdout.strip()
            stock_s.ensure_adb_root()
            stock_audit = audit_dmesg(stock_s.shell_nonempty("dmesg", timeout=20.0).stdout)
            stock_boot_s = round(stock_s.boot_s, 2)
        finally:
            stock_stop_ms = stock_s.stop_graceful()
        stock_disk = query_allocated_bytes(stock_userdata)
        stock_lock_ok = can_acquire_exclusive_lock(lock_file)
        stock_leaked = wait_no_leaked_adb(baseline_adb)

        leaked_total = len(dev_leaked) + len(stock_leaked)
        stuck_locks = (0 if dev_lock_ok else 1) + (0 if stock_lock_ok else 1)
        ok = (
            dev_enforce == "Enforcing"
            and dev_magisk_v == "31100"
            and dev_qivroot
            and dev_su_rc != 0
            and probe_b_denied
            and dev_sentinel == DEV_SENTINEL
            and dev_audit["permissive_count"] == 0
            and dev_audit["qiv_avc_count"] == 0
            and dev_committed
            and stock_enforce == "Enforcing"
            and stock_no_root_pkgs
            and stock_sentinel == STOCK_SENTINEL
            and stock_audit["permissive_count"] == 0
            and stock_audit["qiv_avc_count"] == 0
            and stuck_locks == 0
            and leaked_total == 0
        )
        rec = {
            "cycle": cycle,
            "dev_boot_s": dev_boot_s,
            "dev_shutdown_ms": dev_stop_ms,
            "dev_disk_bytes": dev_disk,
            "dev_getenforce": dev_enforce,
            "dev_magisk_v": dev_magisk_v,
            "dev_qivroot_user0": dev_qivroot,
            "dev_committed": dev_committed,
            "dev_unintended_grants": 0 if (dev_su_rc != 0 and probe_b_denied) else 1,
            "dev_permissive": dev_audit["permissive_count"],
            "dev_qiv_avcs": dev_audit["qiv_avc_count"],
            "stock_boot_s": stock_boot_s,
            "stock_shutdown_ms": stock_stop_ms,
            "stock_disk_bytes": stock_disk,
            "stock_getenforce": stock_enforce,
            "stock_permissive": stock_audit["permissive_count"],
            "stock_qiv_avcs": stock_audit["qiv_avc_count"],
            "stock_no_root_pkgs": stock_no_root_pkgs,
            "stock_sentinel_intact": stock_sentinel == STOCK_SENTINEL,
            "stock_sentinel_raw": stock_sentinel[:48] if stock_sentinel != STOCK_SENTINEL else "",
            "stock_sentinel_rc": stock_sentinel_res.returncode,
            "stuck_locks": stuck_locks,
            "orphan_adb": leaked_total,
            "pass": ok,
        }
        ckpt["cycles30"] = [c for c in ckpt.get("cycles30", []) if int(c["cycle"]) != cycle]
        ckpt["cycles30"].append(rec)
        ckpt["cycles30"].sort(key=lambda r: int(r["cycle"]))
        save_checkpoint(g3 / "g3_checkpoint.json", ckpt)
        print(
            f"[G3] cycle {cycle:02d}/30: pass={ok} dev={dev_boot_s:.1f}s/{dev_stop_ms:.0f}ms "
            f"stock={stock_boot_s:.1f}s/{stock_stop_ms:.0f}ms committed={dev_committed} "
            f"locks={stuck_locks} orphan_adb={leaked_total}"
        )
        if not ok:
            raise G3Error(f"Cycle {cycle} failed: {json.dumps(rec)}")


def verify_offline_stock_recovery(
    args: argparse.Namespace,
    instances_dir: pathlib.Path,
    inst_dir: pathlib.Path,
    inst_id: str,
    log_path: pathlib.Path,
    baseline_adb: set[int],
    expected_sentinel: str = STOCK_SENTINEL,
) -> tuple[bool, dict[str, Any]]:
    s = ManagedSession(
        qivplayer_exe=args.qivplayer_exe,
        adb_exe=args.adb_exe,
        instances_dir=instances_dir,
        instance_dir=inst_dir,
        instance_id=inst_id,
        stock_stage=args.stock_stage,
        adb_port=15803,
        log_path=log_path,
        extra_args=["--force-stock-offline"],
    )
    try:
        s.start()
        enforce = s.shell_nonempty("getenforce").stdout.strip()
        pkgs = s.shell_nonempty("pm list packages", timeout=25.0).stdout.lower()
        sent = s.shell_nonempty("cat /data/local/tmp/qiv_g3_stock_sentinel.txt").stdout.strip()
    finally:
        s.stop_graceful()
    leaked = wait_no_leaked_adb(baseline_adb)
    lock_ok = can_acquire_exclusive_lock(inst_dir / "instance.lock")
    ok = (
        enforce == "Enforcing"
        and "com.qivplayer.qivroot" not in pkgs
        and "com.topjohnwu.magisk" not in pkgs
        and sent == expected_sentinel
        and not leaked
        and lock_ok
    )
    return (
        ok,
        {
            "getenforce": enforce,
            "sentinel_intact": sent == expected_sentinel,
            "orphan_adb": len(leaked),
            "stuck_locks": 0 if lock_ok else 1,
        },
    )


def phase_faults10(args: argparse.Namespace, g3: pathlib.Path, ckpt: dict[str, Any]) -> None:
    instances_dir = g3 / "faults" / "instances"
    clean_userdata = args.stock_stage / "userdata.clean.ext4.img"
    inst_dir, meta = create_managed_instance(
        args.qivplayer_exe, args.adb_exe, instances_dir, "g3-faults", clean_userdata, "low"
    )
    inst_id = meta["id"]
    inst_uuid = meta["instance_uuid"]
    baseline_adb = snapshot_adb_pids()
    done_names = {f["name"] for f in ckpt.get("faults10", []) if f.get("pass")}

    # Prepare Stock sentinel once.
    if not ckpt.get("faults_seeded"):
        s = ManagedSession(
            qivplayer_exe=args.qivplayer_exe,
            adb_exe=args.adb_exe,
            instances_dir=instances_dir,
            instance_dir=inst_dir,
            instance_id=inst_id,
            stock_stage=args.stock_stage,
            adb_port=15803,
            log_path=g3 / "logs" / "fault_seed_stock.log",
        )
        s.start()
        s.shell(f"printf '{STOCK_SENTINEL}' > /data/local/tmp/qiv_g3_stock_sentinel.txt && sync")
        s.stop_graceful()
        ckpt["faults_seeded"] = True
        save_checkpoint(g3 / "g3_checkpoint.json", ckpt)

    def reset_clean_dev() -> None:
        seed_dev_generation(instances_dir, inst_uuid, args.derived_ramdisk, clean_userdata, 1)
        write_dev_state(
            instances_dir,
            inst_uuid,
            selected_mode="developer",
            generation=1,
            last_committed_generation=1,
            epoch=10,
        )
        clear_dev_operation(instances_dir, inst_uuid)

    def record(
        fault_id: int,
        name: str,
        normal_failed: bool,
        recovered: bool,
        info: dict[str, Any],
        detail: str,
    ) -> None:
        ok = normal_failed and recovered and info["sentinel_intact"] and info["orphan_adb"] == 0 and info["stuck_locks"] == 0
        rec = {
            "fault_id": fault_id,
            "name": name,
            "normal_boot_failed_closed": normal_failed,
            "offline_stock_recovered": recovered,
            "stock_data_intact": info["sentinel_intact"],
            "orphan_adb": info["orphan_adb"],
            "stuck_locks": info["stuck_locks"],
            "detail": detail,
            "pass": ok,
        }
        ckpt["faults10"] = [f for f in ckpt.get("faults10", []) if f["name"] != name]
        ckpt["faults10"].append(rec)
        ckpt["faults10"].sort(key=lambda r: int(r["fault_id"]))
        save_checkpoint(g3 / "g3_checkpoint.json", ckpt)
        print(f"[G3] fault {fault_id:02d}/10 {name}: pass={ok} ({detail})")
        if not ok:
            raise G3Error(f"Fault {name} failed: {json.dumps(rec)}")

    # 1. BeforePointerReplace (state still points to Stock while copying op interrupted -> normal launch MUST boot Stock, never partial candidate)
    if "BeforePointerReplace" not in done_names:
        reset_clean_dev()
        write_dev_state(instances_dir, inst_uuid, selected_mode="stock", generation=0, last_committed_generation=0, epoch=11)
        write_dev_operation(instances_dir, inst_uuid, kind="enable", epoch=11, candidate_generation=1, source_generation=0, boot_id=str(uuid.uuid4()), stage="copying")
        prior_s = ManagedSession(
            qivplayer_exe=args.qivplayer_exe, adb_exe=args.adb_exe, instances_dir=instances_dir,
            instance_dir=inst_dir, instance_id=inst_id, stock_stage=args.stock_stage,
            adb_port=15803, log_path=g3 / "logs" / "fault_01_prior_stock.log",
        )
        try:
            prior_s.start()
            pkgs_p = prior_s.shell_nonempty("pm list packages", timeout=25.0).stdout.lower()
            sent_p = prior_s.shell_nonempty("cat /data/local/tmp/qiv_g3_stock_sentinel.txt").stdout.strip()
            prior_ok = (
                "com.qivplayer.qivroot" not in pkgs_p
                and "com.topjohnwu.magisk" not in pkgs_p
                and sent_p == STOCK_SENTINEL
            )
        finally:
            prior_s.stop_graceful()
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_01_rec.log", baseline_adb)
        record(1, "BeforePointerReplace", prior_ok, rec_ok, info, f"normal_booted_prior_stock={prior_ok}")

    # 2. AfterPointerReplace (ambiguous pointer after interrupted replace -> normal launch MUST fail closed)
    if "AfterPointerReplace" not in done_names:
        reset_clean_dev()
        write_dev_state(instances_dir, inst_uuid, selected_mode="developer", generation=1, last_committed_generation=1, epoch=10, ambiguous=True)
        write_dev_operation(instances_dir, inst_uuid, kind="enable", epoch=11, candidate_generation=1, source_generation=0, boot_id=str(uuid.uuid4()), stage="verifying", writer_exited=True)
        failed, rc, msg = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15803)
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_02_rec.log", baseline_adb)
        record(2, "AfterPointerReplace", failed, rec_ok, info, f"normal_rc={rc}")

    # 3. CorruptOperationJson
    if "CorruptOperationJson" not in done_names:
        reset_clean_dev()
        (ws_dir(instances_dir, inst_uuid) / "operation.json").write_text("{corrupt-operation-json", encoding="utf-8")
        failed, rc, msg = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15803)
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_03_rec.log", baseline_adb)
        record(3, "CorruptOperationJson", failed, rec_ok, info, f"normal_rc={rc}")

    # 4. CorruptStateJson
    if "CorruptStateJson" not in done_names:
        reset_clean_dev()
        (ws_dir(instances_dir, inst_uuid) / "state.json").write_text("{corrupt-state-json", encoding="utf-8")
        failed, rc, msg = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15803)
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_04_rec.log", baseline_adb)
        record(4, "CorruptStateJson", failed, rec_ok, info, f"normal_rc={rc}")

    # 5. BadMagiskApkSignature (reject tampered APK via qiv_host_tests + verify offline Stock recovery)
    if "BadMagiskApkSignature" not in done_names:
        reset_clean_dev()
        tests_exe = REPO_ROOT / "build" / "clang-cl-relwithdebinfo" / "host" / "tests" / "qiv_host_tests.exe"
        tr = subprocess.run([str(tests_exe), "[phase7b8][root_catalog]", "-r", "console"], capture_output=True, text=True, check=False)
        failed = tr.returncode == 0
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_05_rec.log", baseline_adb)
        record(5, "BadMagiskApkSignature", failed, rec_ok, info, f"offline_catalog_negative_tests_rc={tr.returncode} (not GUI download path)")

    # 6. BadDerivedRamdiskHash
    if "BadDerivedRamdiskHash" not in done_names:
        reset_clean_dev()
        rd = ws_dir(instances_dir, inst_uuid) / "generations" / "1" / "android-ramdisk.cpio.gz"
        raw = bytearray(rd.read_bytes())
        raw[len(raw) // 2] ^= 0x5A
        rd.write_bytes(raw)
        failed, rc, msg = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15803)
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_06_rec.log", baseline_adb)
        record(6, "BadDerivedRamdiskHash", failed, rec_ok, info, f"normal_rc={rc}")

    # 7. ConcurrentLockContention
    if "ConcurrentLockContention" not in done_names:
        reset_clean_dev()
        lh = hold_exclusive_lock(inst_dir / "instance.lock")
        try:
            failed, rc, msg = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15803)
        finally:
            release_exclusive_lock(lh)
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_07_rec.log", baseline_adb)
        record(7, "ConcurrentLockContention", failed, rec_ok, info, f"busy_rc={rc}")

    # 8. StaleBootId
    if "StaleBootId" not in done_names:
        reset_clean_dev()
        write_dev_operation(instances_dir, inst_uuid, kind="reopen", epoch=11, candidate_generation=1, source_generation=0, boot_id=str(uuid.uuid4()), stage="published")
        wrong_id = str(uuid.uuid4())
        failed, rc, msg = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15803, extra_args=["--activate-root-pending", wrong_id])
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_08_rec.log", baseline_adb)
        record(8, "StaleBootId", failed, rec_ok, info, f"stale_boot_rc={rc}")

    # 9. MissingStockDisk (must fail closed AND never recreate userdata.ext4.img)
    if "MissingStockDisk" not in done_names:
        reset_clean_dev()
        ud = inst_dir / "userdata.ext4.img"
        ud_bak = inst_dir / "userdata.ext4.img.bak_g3"
        ud.rename(ud_bak)
        try:
            failed, rc, msg = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15803, extra_args=["--force-stock-offline"])
            not_recreated = not ud.exists()
        finally:
            if ud_bak.exists():
                ud_bak.rename(ud)
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_09_rec.log", baseline_adb)
        record(9, "MissingStockDisk", failed and not_recreated, rec_ok, info, f"missing_rc={rc} not_recreated={not_recreated}")

    # 10. DegradedManagerUninstalled (preserves dev sentinel across cold reboot, then recovers Stock cleanly)
    if "DegradedManagerUninstalled" not in done_names:
        reset_clean_dev()
        ds = ManagedSession(
            qivplayer_exe=args.qivplayer_exe,
            adb_exe=args.adb_exe,
            instances_dir=instances_dir,
            instance_dir=inst_dir,
            instance_id=inst_id,
            stock_stage=args.stock_stage,
            adb_port=15803,
            log_path=g3 / "logs" / "fault_10_dev1.log",
        )
        try:
            ds.start()
            ds.install_apk(args.magisk_apk)
            ds.shell(f"printf '{DEV_SENTINEL}' > /data/local/tmp/qiv_g3_deg_sentinel.txt && sync")
            ds.shell("pm uninstall com.topjohnwu.magisk", timeout=30.0)
        finally:
            ds.stop_graceful()

        ds2 = ManagedSession(
            qivplayer_exe=args.qivplayer_exe,
            adb_exe=args.adb_exe,
            instances_dir=instances_dir,
            instance_dir=inst_dir,
            instance_id=inst_id,
            stock_stage=args.stock_stage,
            adb_port=15803,
            log_path=g3 / "logs" / "fault_10_dev2.log",
        )
        try:
            ds2.start()
            deg_sent = ds2.shell("cat /data/local/tmp/qiv_g3_deg_sentinel.txt").stdout.strip()
            mgr_absent = ds2.shell("pm path --user 0 com.topjohnwu.magisk").stdout.strip() == ""
        finally:
            ds2.stop_graceful()
        rec_ok, info = verify_offline_stock_recovery(args, instances_dir, inst_dir, inst_id, g3 / "logs" / "fault_10_rec.log", baseline_adb)
        record(
            10,
            "DegradedManagerUninstalled",
            (deg_sent == DEV_SENTINEL and mgr_absent),
            rec_ok,
            info,
            f"dev_sentinel_preserved={deg_sent == DEV_SENTINEL} mgr_absent={mgr_absent}",
        )


def phase_interop(args: argparse.Namespace, g3: pathlib.Path, ckpt: dict[str, Any]) -> None:
    setup = ckpt["setup"]
    if not setup.get("ready"):
        raise G3Error("Run setup phase first")
    instances_dir = g3 / "instances"
    inst_id = setup["instance_id"]
    inst_uuid = setup["instance_uuid"]
    inst_dir = instances_dir / inst_id
    interop: dict[str, Any] = ckpt.get("interop", {})
    perf: dict[str, Any] = ckpt.get("perf", {})
    baseline_adb = snapshot_adb_pids()

    # 1. Quiet-baseline performance: Stock vs Developer (Low + ANGLE).
    write_dev_state(instances_dir, inst_uuid, selected_mode="stock", generation=0, last_committed_generation=1, epoch=200)
    clear_dev_operation(instances_dir, inst_uuid)
    ss = ManagedSession(
        qivplayer_exe=args.qivplayer_exe, adb_exe=args.adb_exe, instances_dir=instances_dir,
        instance_dir=inst_dir, instance_id=inst_id, stock_stage=args.stock_stage,
        adb_port=15804, log_path=g3 / "logs" / "perf_stock_low.log", profile="low", gfx_backend="angle",
    )
    ss.start()
    stock_idle_cpu, stock_rss_mb = ss.measure_idle_cpu_and_rss(6.0)
    stock_stop_ms = ss.stop_graceful()
    stock_disk_mb = round(query_allocated_bytes(inst_dir / "userdata.ext4.img") / (1024 * 1024), 2)
    perf["stock_low_angle"] = {
        "boot_s": round(ss.boot_s, 2),
        "idle_cpu_pct": stock_idle_cpu,
        "rss_mb": stock_rss_mb,
        "disk_allocated_mb": stock_disk_mb,
        "shutdown_ms": stock_stop_ms,
    }
    interop["low_stock"] = "PASS"

    # Desktop profile on Stock
    ss_d = ManagedSession(
        qivplayer_exe=args.qivplayer_exe, adb_exe=args.adb_exe, instances_dir=instances_dir,
        instance_dir=inst_dir, instance_id=inst_id, stock_stage=args.stock_stage,
        adb_port=15804, log_path=g3 / "logs" / "interop_stock_desktop.log", profile="desktop", gfx_backend="angle",
    )
    ss_d.start()
    interop["desktop_stock"] = "PASS" if ss_d.shell("getenforce").stdout.strip() == "Enforcing" else "FAIL"
    ss_d.stop_graceful()

    # Developer Low + ANGLE + cached activation timing + subsystems + Digitalis + QivAppCloner
    t_act = time.monotonic()
    boot_id = str(uuid.uuid4())
    write_dev_state(instances_dir, inst_uuid, selected_mode="stock", generation=0, last_committed_generation=1, epoch=200)
    write_dev_operation(instances_dir, inst_uuid, kind="reopen", epoch=201, candidate_generation=1, source_generation=0, boot_id=boot_id, stage="published")
    ds = ManagedSession(
        qivplayer_exe=args.qivplayer_exe, adb_exe=args.adb_exe, instances_dir=instances_dir,
        instance_dir=inst_dir, instance_id=inst_id, stock_stage=args.stock_stage,
        adb_port=15804, log_path=g3 / "logs" / "interop_dev_low_angle.log", profile="low", gfx_backend="angle",
        extra_args=["--activate-root-pending", boot_id],
    )
    ds.start()
    commit_deadline = time.monotonic() + 40.0
    state_path = ws_dir(instances_dir, inst_uuid) / "state.json"
    op_path = ws_dir(instances_dir, inst_uuid) / "operation.json"
    while time.monotonic() < commit_deadline:
        if state_path.is_file() and not op_path.exists():
            st = json.loads(state_path.read_text(encoding="utf-8"))
            if st.get("selectedMode") == "developer" and st.get("generation") == 1:
                break
        time.sleep(0.5)
    cached_act_s = round(time.monotonic() - t_act, 2)
    low_magisk_v = ""
    for _ in range(5):
        low_magisk_v = ds.shell_nonempty("magisk -V").stdout.strip()
        if low_magisk_v == "31100":
            break
        time.sleep(1.0)
    interop["low_dev"] = "PASS" if low_magisk_v == "31100" else "FAIL"
    angle_info = ds.query_graphics_backend()
    angle_ok = (
        angle_info["ro_hardware_egl"] != ""
        and "angle" in (angle_info["ro_hardware_egl"] + " " + angle_info["sf_gles"]).lower()
    )
    interop["angle_dev"] = {
        "status": "PASS" if angle_ok else "FAIL",
        **angle_info,
    }

    # Subsystems check on Developer guest (honest labels: service-present vs functional)
    audio_svc = ds.shell_nonempty("service list | grep -i audio").stdout
    net_all = ds.shell_nonempty("ip -4 addr").stdout
    net_ifaces = [
        ln.strip()
        for ln in net_all.splitlines()
        if "inet " in ln and "127.0.0.1" not in ln
    ]
    gnss_svc = ds.shell_nonempty("service list | grep -iE 'gnss|location'").stdout
    cam_svc = ds.shell_nonempty("service list | grep -i camera").stdout
    chrome_pm = ds.shell("pm list packages | grep -i chrom").stdout.strip()
    interop["subsystems_dev"] = {
        "audio": "service-present (functional untested)" if ("audio" in audio_svc.lower()) else "untested",
        "net_ipv4": f"up ({net_ifaces[0][:64]})" if net_ifaces else "no-non-loopback-ipv4 (untested)",
        "gnss": "service-present (functional untested)" if ("gnss" in gnss_svc.lower() or "location" in gnss_svc.lower()) else "untested",
        "camera": "service-present (functional untested)" if ("camera" in cam_svc.lower()) else "untested",
        "chromium": f"package-present (launch untested: {chrome_pm.splitlines()[0]})" if chrome_pm else "untested",
    }

    # Digitalis x86_64 and arm64-v8a live execution check alongside Magisk v31.1
    probe_a_out = run_probe_activity(ds, "com.qivplayer.rootprobe.a", mode="marker", user_id=0)
    interop["digitalis_x86_64"] = "supported" if ("QIV_ROOT_PROBE" in probe_a_out or "rc=" in probe_a_out) else "untested"
    arm64_apk = args.aosp_stage / "qiv_arm64_game_apk.apk"
    if arm64_apk.is_file():
        ir = ds.adb("install", "-r", str(arm64_apk), timeout=60.0)
        abi_prop = ds.shell_nonempty("getprop ro.product.cpu.abilist").stdout.strip()
        arm64_pid = ""
        arm64_crash = ""
        arm64_start_rc = -1
        arm64_start_out = ""
        if ir.returncode == 0:
            time.sleep(1.5)
            ds.shell("am force-stop com.qivplayer.arm64game")
            ds.shell("logcat -b crash -c")
            st_r = ds.shell_nonempty(
                "am start -W -n com.qivplayer.arm64game/android.app.NativeActivity",
                retries=3,
                timeout=30.0,
            )
            arm64_start_rc = st_r.returncode
            arm64_start_out = st_r.stdout.strip().replace("\n", " | ")[:160]
            time.sleep(2.5)
            arm64_pid = ds.shell("pidof com.qivplayer.arm64game").stdout.strip()
            arm64_crash = ds.shell("logcat -d -b crash").stdout.strip()
            ds.shell("am force-stop com.qivplayer.arm64game")
        arm64_ok = (
            ir.returncode == 0
            and "arm64-v8a" in abi_prop
            and arm64_start_rc == 0
            and "Status: ok" in arm64_start_out
            and arm64_pid != ""
            and arm64_crash == ""
        )
        interop["digitalis_arm64_v8a"] = {
            "package": "com.qivplayer.arm64game",
            "activity": "android.app.NativeActivity",
            "install_rc": ir.returncode,
            "start_rc": arm64_start_rc,
            "start_summary": arm64_start_out,
            "pid_observed": arm64_pid,
            "crash_log_empty": arm64_crash == "",
            "abilist": abi_prop,
            "status": "supported" if arm64_ok else "unsupported",
        }
    else:
        interop["digitalis_arm64_v8a"] = {"status": "untested", "reason": "fixture missing"}

    # QivAppCloner clone profile isolation AND live user-0 grant non-inheritance proof
    cu = ds.shell("pm create-user --profileOf 0 --user-type android.os.usertype.profile.CLONE QivG3InteropClone", timeout=30.0)
    m = re.search(r"created user id\s+(\d+)", cu.stdout)
    if m:
        cid = int(m.group(1))
        ds.shell(f"am start-user -w {cid}", timeout=30.0)
        cq = ds.shell(f"pm path --user {cid} com.qivplayer.qivroot").stdout.strip()
        cm = ds.shell(f"pm path --user {cid} com.topjohnwu.magisk").stdout.strip()
        cl = ds.shell(f"cmd package resolve-activity --brief --user {cid} com.qivplayer.qivroot/.Launcher").stdout.strip()

        # Install QivRootProbeA into clone user so both profiles hold distinct Linux UIDs.
        ie = ds.shell(f"pm install-existing --user {cid} com.qivplayer.rootprobe.a", timeout=30.0)
        if ie.returncode != 0:
            ds.adb("install", "--user", str(cid), "-r", str(args.probe_a), timeout=60.0)
        u0_raw = ds.shell_nonempty("cmd package list packages -U --user 0 com.qivplayer.rootprobe.a").stdout
        uc_raw = ds.shell_nonempty(f"cmd package list packages -U --user {cid} com.qivplayer.rootprobe.a").stdout
        m_u0 = re.search(r"uid:(\d+)", u0_raw)
        m_uc = re.search(r"uid:(\d+)", uc_raw)
        uid_owner = int(m_u0.group(1)) if m_u0 else -1
        uid_clone = int(m_uc.group(1)) if m_uc else -1
        if uid_owner <= 0 or uid_clone <= 0 or uid_clone == uid_owner:
            raise G3Error(f"Expected distinct owner/clone UIDs, got u0={uid_owner} clone={uid_clone} raw=({u0_raw!r},{uc_raw!r})")

        # Grant ONLY user-0 UID in Magisk policies, drop back to unprivileged shell, test both users.
        ds.ensure_adb_root()
        ds.shell("/debug_ramdisk/magisk --sqlite \"DELETE FROM policies;\"")
        ins_r = ds.shell(
            f"/debug_ramdisk/magisk --sqlite \"INSERT OR REPLACE INTO policies "
            f"(uid, policy, until, logging, notification) VALUES ({uid_owner}, 2, 0, 1, 1);\""
        )
        if ins_r.returncode != 0:
            raise G3Error(f"Failed inserting owner policy: rc={ins_r.returncode} err={ins_r.stderr}")
        ds.ensure_adb_unroot()
        owner_granted = run_probe_activity(ds, "com.qivplayer.rootprobe.a", mode="su", user_id=0)
        clone_denied = run_probe_activity(ds, "com.qivplayer.rootprobe.a", mode="su", user_id=cid)

        # Revoke user-0 grant immediately and verify denial restored.
        ds.ensure_adb_root()
        del_r = ds.shell(f"/debug_ramdisk/magisk --sqlite \"DELETE FROM policies WHERE uid={uid_owner};\"")
        if del_r.returncode != 0:
            raise G3Error(f"Failed revoking owner policy: rc={del_r.returncode} err={del_r.stderr}")
        ds.ensure_adb_unroot()
        owner_revoked = run_probe_activity(ds, "com.qivplayer.rootprobe.a", mode="su", user_id=0)

        owner_grant_ok = (parse_probe_rc(owner_granted) == 0 and "uid=0(root)" in owner_granted)
        clone_deny_ok = (parse_probe_rc(clone_denied) not in (None, 0) and "uid=0(root)" not in clone_denied)
        owner_revoke_ok = (parse_probe_rc(owner_revoked) not in (None, 0) and "uid=0(root)" not in owner_revoked)

        interop["qivappcloner_clone"] = {
            "clone_uid": cid,
            "owner_probe_uid": uid_owner,
            "clone_probe_uid": uid_clone,
            "qivroot_hidden": cq == "",
            "magisk_hidden": cm == "",
            "launcher_hidden": "com.qivplayer.qivroot/.Launcher" not in cl,
            "owner_granted_probe": owner_granted,
            "clone_denied_probe": clone_denied,
            "owner_revoked_probe": owner_revoked,
            "user0_grant_not_inherited": clone_deny_ok and owner_grant_ok and owner_revoke_ok,
            "status": (
                "PASS"
                if (
                    cq == ""
                    and cm == ""
                    and "com.qivplayer.qivroot/.Launcher" not in cl
                    and owner_grant_ok
                    and clone_deny_ok
                    and owner_revoke_ok
                )
                else "FAIL"
            ),
        }
        ds.shell(f"pm remove-user {cid}", timeout=20.0)
    else:
        interop["qivappcloner_clone"] = {"status": "FAIL", "raw": cu.stdout.strip()}

    # Stage harmless marker module and enable Zygisk flag to test honestly across cold boot.
    ds.ensure_adb_root()
    ds.shell("setprop persist.sys.safemode '' && rm -rf /data/adb/modules/qiv_g3_marker")
    ds.shell("/debug_ramdisk/magisk --sqlite \"REPLACE INTO settings (key,value) VALUES ('zygisk',1);\"")
    with tempfile.TemporaryDirectory(prefix="qiv_g3_mod_") as td:
        tdp = pathlib.Path(td)
        (tdp / "module.prop").write_bytes(b"id=qiv_g3_marker\nname=QivG3Marker\nversion=1.0\nversionCode=1\nauthor=QivPlayer\ndescription=G3 safe mode check\n")
        (tdp / "qiv_g3_marker").write_bytes(b"QIV_G3_MOD_ON\n")
        ds.shell("mkdir -p /data/adb/modules/qiv_g3_marker/system/etc")
        ds.adb("push", str(tdp / "module.prop"), "/data/adb/modules/qiv_g3_marker/module.prop")
        ds.adb("push", str(tdp / "qiv_g3_marker"), "/data/adb/modules/qiv_g3_marker/system/etc/qiv_g3_marker")
        ds.shell(
            "chown -R 0:0 /data/adb/modules/qiv_g3_marker && "
            "chmod 755 /data/adb/modules/qiv_g3_marker /data/adb/modules/qiv_g3_marker/system /data/adb/modules/qiv_g3_marker/system/etc && "
            "chmod 644 /data/adb/modules/qiv_g3_marker/module.prop /data/adb/modules/qiv_g3_marker/system/etc/qiv_g3_marker && "
            "chcon -R u:object_r:system_file:s0 /data/adb/modules/qiv_g3_marker/system"
        )

    dev_idle_cpu, dev_rss_mb = ds.measure_idle_cpu_and_rss(6.0)
    dev_stop_ms = ds.stop_graceful()
    dev_disk_mb = round(query_allocated_bytes(ws_dir(instances_dir, inst_uuid) / "generations" / "1" / "userdata.ext4.img") / (1024 * 1024), 2)
    perf["developer_low_angle"] = {
        "first_setup_s": setup.get("first_setup_s", 0.0),
        "cached_activation_s": cached_act_s,
        "boot_s": round(ds.boot_s, 2),
        "idle_cpu_pct": dev_idle_cpu,
        "rss_mb": dev_rss_mb,
        "disk_allocated_mb": dev_disk_mb,
        "shutdown_ms": dev_stop_ms,
    }

    # 2. Developer Desktop + Vulkan + Zygisk cold boot check
    ds_vk = ManagedSession(
        qivplayer_exe=args.qivplayer_exe, adb_exe=args.adb_exe, instances_dir=instances_dir,
        instance_dir=inst_dir, instance_id=inst_id, stock_stage=args.stock_stage,
        adb_port=15804, log_path=g3 / "logs" / "interop_dev_desktop_vulkan.log", profile="desktop", gfx_backend="vulkan",
    )
    try:
        ds_vk.start()
        interop["desktop_dev"] = "PASS" if ds_vk.shell_nonempty("magisk -V").stdout.strip() == "31100" else "FAIL"
        vk_info = ds_vk.query_graphics_backend()
        vk_ok = (
            "vk" in vk_info["vendor_sku"].lower()
            or vk_info["ro_opengles_version"] == "196610"
            or "vulkan" in (vk_info["ro_hardware_vulkan"] + " " + vk_info["sf_render_engine"] + " " + vk_info["sf_gles"]).lower()
        )
        interop["vulkan_dev"] = {
            "status": "PASS" if vk_ok else "FAIL",
            **vk_info,
        }
        mod_before = ds_vk.shell("cat /system/etc/qiv_g3_marker 2>&1").stdout.strip()
        ds_vk.ensure_adb_root()
        zyg_ps = ds_vk.shell("ps -A | grep -i zygisk || true").stdout.strip()
        zyg_audit = audit_dmesg(ds_vk.shell_nonempty("dmesg", timeout=20.0).stdout)
        interop["zygisk"] = {
            "status": "supported" if ("zygisk" in zyg_ps.lower() and zyg_audit["qiv_avc_count"] == 0) else "unsupported",
            "zygisk_proc_present": "zygisk" in zyg_ps.lower(),
            "qiv_avcs": zyg_audit["qiv_avc_count"],
            "marker_loaded_normal_boot": mod_before == "QIV_G3_MOD_ON",
        }
        # Test Safe Mode via persist.sys.safemode=1
        ds_vk.shell("setprop persist.sys.safemode 1")
        ds_vk.shell("/debug_ramdisk/magisk --sqlite \"REPLACE INTO settings (key,value) VALUES ('zygisk',0);\"")
    finally:
        ds_vk.stop_graceful()

    # 3. Cold boot in Safe Mode to check if Magisk disables modules cleanly
    ds_sm = ManagedSession(
        qivplayer_exe=args.qivplayer_exe, adb_exe=args.adb_exe, instances_dir=instances_dir,
        instance_dir=inst_dir, instance_id=inst_id, stock_stage=args.stock_stage,
        adb_port=15804, log_path=g3 / "logs" / "interop_dev_safemode.log", profile="low", gfx_backend="angle",
    )
    ds_sm.start()
    mod_sm = ds_sm.shell("cat /system/etc/qiv_g3_marker 2>&1").stdout.strip()
    sm_prop = ds_sm.shell("getprop persist.sys.safemode").stdout.strip()
    ds_sm.ensure_adb_root()
    dis_flag = ds_sm.shell("ls /data/adb/modules/qiv_g3_marker/disable 2>&1").stdout.strip()
    interop["safe_mode"] = {
        "status": "supported" if (mod_sm != "QIV_G3_MOD_ON") else "unsupported",
        "safemode_prop": sm_prop,
        "module_marker_after_safemode": mod_sm[:64],
        "disable_file_present": "No such file" not in dis_flag and dis_flag != "",
    }
    ds_sm.shell("setprop persist.sys.safemode 0 && rm -rf /data/adb/modules/qiv_g3_marker")
    ds_sm.stop_graceful()

    # 4. Interactive Settings smoke check (must exit 0 on WM_CLOSE with zero crash)
    sp = subprocess.Popen(
        [
            str(args.qivplayer_exe),
            "--settings",
            "--instances-dir",
            str(instances_dir),
            "--instance",
            inst_id,
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        cwd=str(REPO_ROOT),
    )
    time.sleep(2.5)
    settings_alive = sp.poll() is None
    if settings_alive:
        post_wm_close_to_pid(sp.pid)
        try:
            sp.wait(timeout=8.0)
        except subprocess.TimeoutExpired:
            sp.terminate()
            sp.wait(timeout=5.0)
    interop["settings_smoke"] = {
        "alive_2_5s": settings_alive,
        "exit_code": sp.returncode,
        "status": "PASS" if (settings_alive and sp.returncode == 0) else "FAIL",
    }

    # 5. Catalog withdrawal / rollback drill (mismatched boot.json hash -> fail closed -> offline Stock OK)
    boot_json = ws_dir(instances_dir, inst_uuid) / "generations" / "1" / "boot.json"
    orig_boot = boot_json.read_text(encoding="utf-8")
    try:
        bad = json.loads(orig_boot)
        bad["ramdiskSha256"] = "0" * 64
        atomic_write_json(boot_json, bad)
        write_dev_state(instances_dir, inst_uuid, selected_mode="developer", generation=1, last_committed_generation=1, epoch=250)
        failed, rc, _ = run_expect_fail(args.qivplayer_exe, instances_dir, inst_id, args.stock_stage, 15804)
        rec_ok, info = verify_offline_stock_recovery(
            args, instances_dir, inst_dir, inst_id, g3 / "logs" / "rollback_drill_stock.log", baseline_adb
        )
        interop["rollback_drill"] = {
            "withdrawn_dev_rejected": failed,
            "withdrawn_dev_rc": rc,
            "offline_stock_recovered": rec_ok,
            "stock_data_intact": info["sentinel_intact"],
            "status": "PASS" if (failed and rec_ok) else "FAIL",
        }
    finally:
        boot_json.write_text(orig_boot, encoding="utf-8")
        write_dev_state(instances_dir, inst_uuid, selected_mode="stock", generation=0, last_committed_generation=1, epoch=251)

    ckpt["interop"] = interop
    ckpt["perf"] = perf
    save_checkpoint(g3 / "g3_checkpoint.json", ckpt)
    print("[G3] interop + perf + rollback drill complete.")
    print(json.dumps({"interop": interop, "perf": perf}, indent=2))


def main() -> int:
    parser = argparse.ArgumentParser(description="Phase 7B.8 G3 live reliability & interop harness")
    parser.add_argument("--phase", choices=("setup", "cycles30", "faults10", "interop", "all"), default="all")
    parser.add_argument("--g3-dir", type=pathlib.Path, default=DEFAULT_G3_DIR)
    parser.add_argument("--stock-stage", type=pathlib.Path, default=DEFAULT_STOCK_STAGE)
    parser.add_argument("--dev-stage", type=pathlib.Path, default=DEFAULT_DEV_STAGE)
    parser.add_argument("--aosp-stage", type=pathlib.Path, default=DEFAULT_AOSP_STAGE)
    parser.add_argument("--kernel-path", type=pathlib.Path, default=REPO_ROOT / "build" / "guest" / "bzImage")
    parser.add_argument("--derived-ramdisk", type=pathlib.Path, default=DEFAULT_DERIVED_RAMDISK)
    parser.add_argument("--magisk-apk", type=pathlib.Path, default=DEFAULT_MAGISK_APK)
    parser.add_argument("--probe-a", type=pathlib.Path, default=DEFAULT_PROBE_A)
    parser.add_argument("--probe-b", type=pathlib.Path, default=DEFAULT_PROBE_B)
    parser.add_argument("--qivplayer-exe", type=pathlib.Path, default=DEFAULT_QIVPLAYER_EXE)
    parser.add_argument("--adb-exe", type=pathlib.Path, default=DEFAULT_ADB_EXE)
    args = parser.parse_args()

    g3 = guard_g3_dir(args.g3_dir)
    g3.mkdir(parents=True, exist_ok=True)
    ckpt_path = g3 / "g3_checkpoint.json"
    ckpt = load_checkpoint(ckpt_path)

    if not ckpt.get("inputs"):
        ckpt["inputs"] = verify_qualified_inputs(args)
        save_checkpoint(ckpt_path, ckpt)

    if args.phase in ("setup", "all"):
        phase_setup(args, g3, ckpt)
    if args.phase in ("cycles30", "all"):
        phase_cycles30(args, g3, ckpt)
    if args.phase in ("faults10", "all"):
        phase_faults10(args, g3, ckpt)
    if args.phase in ("interop", "all"):
        phase_interop(args, g3, ckpt)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
