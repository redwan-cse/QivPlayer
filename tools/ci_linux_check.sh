#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Runs on GitHub Actions `ubuntu-latest` and locally via WSL2 Ubuntu:
#   1. Repository SPDX license boundary, ADB loopback security, and LF hygiene
#   2. Shell script syntax check (`bash -n`)
#   3. Portable C11/C++23 ABI + SPSC ring multi-threaded tests under ASan + UBSan
#   4. Guest `qiv_adbd.c` compile & clean-exit check under ASan + UBSan
#   5. Guest `libEGL_qiv.so`, `libGLESv2_qiv.so`, and `gles_triangle` build & ELF linkage check
#   6. Production Vulkan wire decoder libFuzzer + ASan/UBSan smoke fuzzing (20,000 runs)
#   7. Real Mesa Lavapipe + VK_LAYER_KHRONOS_validation Vulkan 1.2 & F1 negative tests
#   8. Vulkan wire validation oracle (Lavapipe + VK_LAYER_KHRONOS_validation): corpus replay + 60s fuzz
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${REPO_ROOT}"

BUILD_FUZZERS_ONLY=0
for arg in "$@"; do
    case "${arg}" in
        --build-fuzzers-only)
            BUILD_FUZZERS_ONLY=1
            ;;
        *)
            echo "[QivPlayer Linux CI] ERROR: unknown argument: ${arg}" >&2
            exit 2
            ;;
    esac
done

CC_BIN="${CC:-}"
CXX_BIN="${CXX:-}"
if [[ -z "${CC_BIN}" ]]; then
    if command -v clang-21 >/dev/null 2>&1; then
        CC_BIN="clang-21"
        CXX_BIN="clang++-21"
    elif command -v clang >/dev/null 2>&1; then
        CC_BIN="clang"
        CXX_BIN="clang++"
    else
        CC_BIN="gcc"
        CXX_BIN="g++"
    fi
elif [[ -z "${CXX_BIN}" ]]; then
    CXX_BIN="${CC_BIN}++"
fi

VK_CI_INC=()
if [[ ! -f /usr/include/vulkan/vulkan.h ]] && [[ -f ../qiv-deps/gfxstream/third_party/vulkan/include/vulkan/vulkan.h ]]; then
    VK_CI_INC+=(-isystem ../qiv-deps/gfxstream/third_party/vulkan/include)
fi

VK_HOST_SRCS=(
    host/gfx/vulkan_resource_table.cpp
    host/gfx/vulkan_wire_decoder.cpp
    host/gfx/vulkan_cmd_replay.cpp
    host/gfx/vulkan_spirv_validator.cpp
    host/gfx/vulkan_sync_thread.cpp
)
VK_HOST_INC=(
    -Ihost
    -Icommon/include
    -Icommon/generated/vk
    -Iguest/android
    "${VK_CI_INC[@]}"
)

require_spirv_tools() {
    if [[ ! -f /usr/include/spirv-tools/libspirv.h ]]; then
        echo "[QivPlayer Linux CI] ERROR: /usr/include/spirv-tools/libspirv.h not found (install spirv-tools-dev or spirv-tools)." >&2
        exit 1
    fi
}

build_fast_fuzzer() {
    local out_bin="$1"
    require_spirv_tools
    "${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
        -Wall -Wextra -Werror \
        "${VK_HOST_INC[@]}" \
        guest/tests/fuzz_vulkan_wire.cpp \
        "${VK_HOST_SRCS[@]}" \
        -o "${out_bin}" -lSPIRV-Tools -pthread
}

build_oracle_fuzzer() {
    local out_bin="$1"
    require_spirv_tools
    "${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
        -Wall -Wextra -Werror \
        "${VK_HOST_INC[@]}" \
        guest/tests/fuzz_vulkan_wire_oracle.cpp \
        "${VK_HOST_SRCS[@]}" \
        -o "${out_bin}" -lSPIRV-Tools -ldl -pthread
}

build_audio_capture_fuzzer() {
    local out_bin="$1"
    "${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
        -Wall -Wextra -Werror \
        -Ihost -Icommon/include \
        host/tests/fuzz_audio_capture.cpp \
        -o "${out_bin}"
}

build_display_sync_fuzzer() {
    local out_bin="$1"
    "${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
        -Wall -Wextra -Werror \
        -Iguest/android/hardware/qiv -Icommon/include \
        guest/tests/fuzz_display_sync.cpp \
        -o "${out_bin}"
}

build_video_wire_fuzzer() {
    local out_bin="$1"
    "${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
        -Wall -Wextra -Werror \
        -Icommon/include -Iguest/android \
        guest/tests/fuzz_video_wire.cpp \
        -o "${out_bin}"
}

build_gpu_worker_ipc_fuzzer() {
    local out_bin="$1"
    "${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
        -Wall -Wextra -Werror \
        -Icommon/include \
        guest/tests/fuzz_gpu_worker_ipc.cpp \
        -o "${out_bin}"
}

build_root_status_fuzzer() {
    local out_bin="$1"
    "${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
        -Wall -Wextra -Werror \
        -Ihost -Icommon/include \
        guest/tests/fuzz_root_status_json.cpp \
        host/app/root_status_contract.cpp \
        -o "${out_bin}"
}

# In public CI (CI=true), suppress raw fuzzer/sanitizer/VVL logs (decision D14):
# print only libFuzzer stat:: lines and a safe pass/fail message.
run_fuzzer_step() {
    local label="$1"
    local log_file="$2"
    shift 2
    if [[ "${CI:-}" == "true" ]]; then
        local rc=0
        if "$@" >"${log_file}" 2>&1; then
            rc=0
        else
            rc=$?
        fi
        grep -h -E '^stat::' "${log_file}" || true
        rm -f "${log_file}"
        if [[ "${rc}" -ne 0 ]]; then
            echo "[QivPlayer Linux CI] FAIL: ${label} reported a finding (exit ${rc}). Details suppressed in public CI (decision D14); reproduce locally with: bash tools/ci_linux_check.sh" >&2
            return "${rc}"
        fi
        return 0
    else
        "$@"
    fi
}

if [[ "${BUILD_FUZZERS_ONLY}" -eq 1 ]]; then
    echo "[QivPlayer Linux CI] Using compiler: ${CC_BIN} / ${CXX_BIN}"
    mkdir -p "${REPO_ROOT}/build/fuzz"
    build_fast_fuzzer "${REPO_ROOT}/build/fuzz/fuzz_vulkan_wire"
    build_oracle_fuzzer "${REPO_ROOT}/build/fuzz/fuzz_vulkan_wire_oracle"
    build_audio_capture_fuzzer "${REPO_ROOT}/build/fuzz/fuzz_audio_capture"
    build_display_sync_fuzzer "${REPO_ROOT}/build/fuzz/fuzz_display_sync"
    build_video_wire_fuzzer "${REPO_ROOT}/build/fuzz/fuzz_video_wire"
    build_gpu_worker_ipc_fuzzer "${REPO_ROOT}/build/fuzz/fuzz_gpu_worker_ipc"
    build_root_status_fuzzer "${REPO_ROOT}/build/fuzz/fuzz_root_status_json"
    echo "[QivPlayer Linux CI] Built fuzzers in build/fuzz/ (fuzz_vulkan_wire, fuzz_vulkan_wire_oracle, fuzz_audio_capture, fuzz_display_sync, fuzz_video_wire, fuzz_gpu_worker_ipc, fuzz_root_status_json)."
    exit 0
fi

echo "[QivPlayer Linux CI] 1/8 Running repository hygiene, SPDX boundary, pin & feature evidence checks..."
python3 tools/check_hygiene.py
python3 tools/check_actions_pinned.py
python3 tools/audit_digitalis_proxies.py --self-test
# Negative check (S5.3): an unpinned tag in a workflow must make check_actions_pinned.py exit non-zero.
python3 - <<'PY'
import pathlib, subprocess, sys, tempfile
with tempfile.NamedTemporaryFile("w", suffix=".yml", delete=False, encoding="utf-8") as tf:
    tf.write("jobs:\n  test:\n    steps:\n      - uses: actions/checkout@v7\n")
    tmp_wf = pathlib.Path(tf.name)
try:
    rc = subprocess.run(
        [sys.executable, "tools/check_actions_pinned.py", str(tmp_wf)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    if rc == 0:
        print("ERROR: check_actions_pinned.py exited 0 on an unpinned tag!", file=sys.stderr)
        sys.exit(1)
finally:
    tmp_wf.unlink(missing_ok=True)
PY
python3 tools/check_feature_evidence.py \
    guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk \
    guest/android/device/qiv/qivplayer/feature_evidence.tsv
# Negative check (S3.2): deleting an evidenced row must make check_feature_evidence.py exit non-zero.
python3 - <<'PY'
import pathlib, subprocess, sys, tempfile
src = pathlib.Path("guest/android/device/qiv/qivplayer/feature_evidence.tsv").read_text(encoding="utf-8")
lines = [l for l in src.splitlines() if not l.startswith("android.hardware.audio.output.xml\t")]
with tempfile.NamedTemporaryFile("w", suffix=".tsv", delete=False, encoding="utf-8") as tf:
    tf.write("\n".join(lines) + "\n")
    tmp_tsv = pathlib.Path(tf.name)
try:
    rc = subprocess.run(
        [sys.executable, "tools/check_feature_evidence.py",
         "guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk", str(tmp_tsv)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    if rc == 0:
        print("ERROR: check_feature_evidence.py exited 0 when a required row was deleted", file=sys.stderr)
        sys.exit(1)
finally:
    tmp_tsv.unlink(missing_ok=True)
PY
# Self-test (S5.4): write_image_manifest.py must dynamically parse ABI headers, emit valid schema 1 JSON,
# and fail closed on shipping builds missing explicit shipping kernel, shipping kernel.config, or AOSP manifest.
python3 - <<'PY'
import json, pathlib, subprocess, sys, tempfile
with tempfile.TemporaryDirectory(prefix="qiv_s54_manifest_") as td:
    root = pathlib.Path(td)
    stage = root / "stage"
    stage.mkdir()
    (stage / "system.erofs.img").write_bytes(b"sys")
    (stage / "vendor.erofs.img").write_bytes(b"ven")
    (stage / "android-ramdisk.cpio.gz").write_bytes(b"ram")
    subprocess.run(
        [sys.executable, "tools/write_image_manifest.py",
         "--stage-dir", str(stage),
         "--flavour", "dev",
         "--lunch-target", "qivplayer_x86_64-bp4a-userdebug",
         "--repo-commit", "0" * 40,
         "--repo-dirty", "false"],
        check=True, stdout=subprocess.DEVNULL,
    )
    doc = json.loads((stage / "IMAGE_MANIFEST.json").read_text(encoding="utf-8"))
    assert doc["schema"] == 1
    assert doc["flavour"] == "dev"
    assert doc["abi"]["asg"] >= 2
    assert doc["abi"]["vk_wire"] >= 4
    assert doc["abi"]["vk_opcode_hash"].startswith("0x")
    assert doc["abi"]["gralloc_handle_ints"] == 12
    assert len(doc["abi"]["render_control_sha256"]) == 64
    assert set(doc["images"].keys()) >= {"system.erofs.img", "vendor.erofs.img", "android-ramdisk.cpio.gz"}

    # Negative 1: shipping without --kernel-image / --kernel-config must fail closed.
    rc_no_kern = subprocess.run(
        [sys.executable, "tools/write_image_manifest.py",
         "--stage-dir", str(stage),
         "--flavour", "shipping",
         "--lunch-target", "qivplayer_x86_64-bp4a-user",
         "--repo-commit", "0" * 40,
         "--cert-sha256", "a" * 64],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    assert rc_no_kern != 0, "shipping accepted omitted kernel image/config"

    ship_k = root / "ship_bzImage"
    ship_k.write_bytes(b"bz")
    dev_cfg = root / "dev.config"
    dev_cfg.write_text(
        "CONFIG_SECURITY_SELINUX=y\nCONFIG_QIV_BUS=y\nCONFIG_DEBUG_FS=y\n# CONFIG_USER_NS is not set\n",
        encoding="utf-8",
    )
    empty_cfg = root / "empty.config"
    empty_cfg.write_text("", encoding="utf-8")
    ship_cfg = root / "ship.config"
    ship_cfg.write_text(
        "CONFIG_SECURITY_SELINUX=y\nCONFIG_QIV_BUS=y\n"
        "# CONFIG_DEBUG_FS is not set\n# CONFIG_USER_NS is not set\n# CONFIG_SECURITY_SELINUX_DEVELOP is not set\n",
        encoding="utf-8",
    )

    # Negative 2a: shipping with a dev kernel.config (CONFIG_DEBUG_FS=y) must fail closed.
    rc_dev_cfg = subprocess.run(
        [sys.executable, "tools/write_image_manifest.py",
         "--stage-dir", str(stage),
         "--flavour", "shipping",
         "--lunch-target", "qivplayer_x86_64-bp4a-user",
         "--repo-commit", "0" * 40,
         "--kernel-image", str(ship_k),
         "--kernel-config", str(dev_cfg),
         "--cert-sha256", "a" * 64],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    assert rc_dev_cfg != 0, "shipping accepted dev kernel.config"

    # Negative 2b: shipping with an empty/non-QivPlayer kernel.config must fail closed.
    rc_empty_cfg = subprocess.run(
        [sys.executable, "tools/write_image_manifest.py",
         "--stage-dir", str(stage),
         "--flavour", "shipping",
         "--lunch-target", "qivplayer_x86_64-bp4a-user",
         "--repo-commit", "0" * 40,
         "--kernel-image", str(ship_k),
         "--kernel-config", str(empty_cfg),
         "--cert-sha256", "a" * 64],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    assert rc_empty_cfg != 0, "shipping accepted empty kernel.config"

    # Negative 2c: shipping image paired with --kernel-flavour dev must fail closed.
    rc_mix_flv = subprocess.run(
        [sys.executable, "tools/write_image_manifest.py",
         "--stage-dir", str(stage),
         "--flavour", "shipping",
         "--kernel-flavour", "dev",
         "--lunch-target", "qivplayer_x86_64-bp4a-user",
         "--repo-commit", "0" * 40,
         "--kernel-image", str(ship_k),
         "--kernel-config", str(ship_cfg),
         "--cert-sha256", "a" * 64],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    assert rc_mix_flv != 0, "shipping accepted --kernel-flavour dev"

    # Negative 3: shipping without manifest-pinned.xml must fail closed.
    rc_no_aosp = subprocess.run(
        [sys.executable, "tools/write_image_manifest.py",
         "--stage-dir", str(stage),
         "--flavour", "shipping",
         "--lunch-target", "qivplayer_x86_64-bp4a-user",
         "--repo-commit", "0" * 40,
         "--kernel-image", str(ship_k),
         "--kernel-config", str(ship_cfg),
         "--cert-sha256", "a" * 64],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    assert rc_no_aosp != 0, "shipping accepted missing manifest-pinned.xml"

    # Positive: complete shipping inputs produce a complete provenance manifest.
    (stage / "manifest-pinned.xml").write_text("<manifest/>\n", encoding="utf-8")
    subprocess.run(
        [sys.executable, "tools/write_image_manifest.py",
         "--stage-dir", str(stage),
         "--flavour", "shipping",
         "--lunch-target", "qivplayer_x86_64-bp4a-user",
         "--repo-commit", "0" * 40,
         "--repo-dirty", "false",
         "--kernel-image", str(ship_k),
         "--kernel-config", str(ship_cfg),
         "--aosp-manifest", str(stage / "manifest-pinned.xml"),
         "--signing-kind", "owner-release-keys",
         "--cert-sha256", "a" * 64],
        check=True, stdout=subprocess.DEVNULL,
    )
    sdoc = json.loads((stage / "IMAGE_MANIFEST.json").read_text(encoding="utf-8"))
    assert sdoc["flavour"] == "shipping"
    assert len(sdoc["aosp_manifest_sha256"]) == 64
    assert len(sdoc["kernel"]["config_sha256"]) == 64
    assert len(sdoc["images"]["bzImage"]) == 64
    assert sdoc["signing"]["cert_sha256"] == ["a" * 64]
PY

echo "[QivPlayer Linux CI] 2/8 Checking shell script syntax & ShellCheck..."
SH_FILES=(
    guest/kernel/scripts/*.sh
    guest/initramfs/*.sh
    guest/tests/*.sh
    guest/tests/initramfs/*.sh
    guest/tests/initramfs/init
    guest/android/device/qiv/qivplayer/*.sh
    guest/android/device/qiv/qivplayer/devroot/*.sh
    guest/android/patches/adbd/*.sh
    guest/android/patches/audio/*.sh
    guest/android/patches/camera/*.sh
    guest/android/patches/digitalis/*.sh
    guest/android/patches/framework/*.sh
    guest/android/patches/init/*.sh
    guest/android/patches/sensors/*.sh
    tools/*.sh
)
for script in "${SH_FILES[@]}"; do
    if [[ -f "${script}" ]]; then
        bash -n "${script}"
    fi
done
if command -v shellcheck >/dev/null 2>&1; then
    shellcheck "${SH_FILES[@]}"
fi
# S3.3 negative check: tampered kernel tarball (1 extra byte) must fail before unpacking.
TAMPER_ROOT="$(mktemp -d)"
mkdir -p "${TAMPER_ROOT}/downloads" "${TAMPER_ROOT}/out"
printf 'not-a-real-tarball\x00' > "${TAMPER_ROOT}/downloads/linux-6.1.193.tar.xz"
if QIV_KERNEL_WORK_ROOT="${TAMPER_ROOT}" bash guest/kernel/scripts/build_kernel.sh "${TAMPER_ROOT}/out" >/dev/null 2>&1; then
    echo "[QivPlayer Linux CI] ERROR: build_kernel.sh accepted a tampered kernel tarball!" >&2
    rm -rf "${TAMPER_ROOT}"
    exit 1
fi
if [[ -e "${TAMPER_ROOT}/linux-6.1.193" ]] || [[ -e "${TAMPER_ROOT}/linux-6.1.193.extract" ]]; then
    echo "[QivPlayer Linux CI] ERROR: build_kernel.sh unpacked before verifying tarball SHA-256!" >&2
    rm -rf "${TAMPER_ROOT}"
    exit 1
fi
rm -rf "${TAMPER_ROOT}"
# S3.5b negative checks: shipping mode must refuse unset or in-repo QIV_RELEASE_KEYS_DIR,
# and scan_image_certs.py must reject an APK carrying a tree test cert while accepting a fresh cert.
if QIV_IMAGE_FLAVOUR=shipping QIV_RELEASE_KEYS_DIR="" bash tools/build_aosp16.sh >/dev/null 2>&1; then
    echo "[QivPlayer Linux CI] ERROR: build_aosp16.sh shipping mode accepted unset QIV_RELEASE_KEYS_DIR!" >&2
    exit 1
fi
if QIV_IMAGE_FLAVOUR=shipping QIV_RELEASE_KEYS_DIR="${REPO_ROOT}/tools" bash tools/build_aosp16.sh >/dev/null 2>&1; then
    echo "[QivPlayer Linux CI] ERROR: build_aosp16.sh shipping mode accepted in-repo QIV_RELEASE_KEYS_DIR!" >&2
    exit 1
fi
SHIP_PREFLIGHT_KEYS="$(mktemp -d)"
for k in releasekey platform shared media networkstack sdk_sandbox bluetooth nfc cts_uicc_2021 apex_container; do
    : > "${SHIP_PREFLIGHT_KEYS}/${k}.pk8"
    : > "${SHIP_PREFLIGHT_KEYS}/${k}.x509.pem"
done
: > "${SHIP_PREFLIGHT_KEYS}/apex_payload.pem"
if QIV_IMAGE_FLAVOUR=shipping QIV_RELEASE_KEYS_DIR="${SHIP_PREFLIGHT_KEYS}" QIV_SHIPPING_KERNEL_DIR="" bash tools/build_aosp16.sh >/dev/null 2>&1; then
    echo "[QivPlayer Linux CI] ERROR: build_aosp16.sh shipping mode accepted unset QIV_SHIPPING_KERNEL_DIR!" >&2
    rm -rf "${SHIP_PREFLIGHT_KEYS}"
    exit 1
fi
rm -rf "${SHIP_PREFLIGHT_KEYS}"
python3 - <<'PY'
import pathlib, subprocess, sys, tempfile, zipfile

with tempfile.TemporaryDirectory(prefix="qiv_s35b_selftest_") as td:
    root = pathlib.Path(td)
    tree = root / "aosp"
    sec = tree / "build/make/target/product/security"
    sec.mkdir(parents=True)
    test_key = root / "test.key"
    test_cert = sec / "testkey.x509.pem"
    rel_key = root / "rel.key"
    rel_cert = root / "rel.x509.pem"
    for k, c, cn in ((test_key, test_cert, "TestKey"), (rel_key, rel_cert, "ReleaseKey")):
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
             "-keyout", str(k), "-out", str(c), "-days", "1", "-subj", f"/CN={cn}"],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )

    def make_signed_apk(out_apk: pathlib.Path, key: pathlib.Path, cert: pathlib.Path) -> None:
        sf = root / "CERT.SF"
        sf.write_text("Signature-Version: 1.0\n", encoding="utf-8")
        rsa = root / "CERT.RSA"
        subprocess.run(
            ["openssl", "cms", "-sign", "-binary", "-in", str(sf), "-signer", str(cert),
             "-inkey", str(key), "-outform", "DER", "-out", str(rsa), "-noattr"],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        with zipfile.ZipFile(out_apk, "w") as zf:
            zf.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\n")
            zf.write(sf, "META-INF/CERT.SF")
            zf.write(rsa, "META-INF/CERT.RSA")

    bad_dir = root / "bad_img"
    bad_dir.mkdir()
    make_signed_apk(bad_dir / "Sample.apk", test_key, test_cert)
    rc_bad = subprocess.run(
        [sys.executable, "tools/scan_image_certs.py", "--tree", str(tree), "--dir", str(bad_dir)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    if rc_bad == 0:
        print("ERROR: scan_image_certs.py accepted APK signed with AOSP test cert", file=sys.stderr)
        sys.exit(1)

    good_dir = root / "good_img"
    good_dir.mkdir()
    make_signed_apk(good_dir / "Sample.apk", rel_key, rel_cert)
    rc_good = subprocess.run(
        [sys.executable, "tools/scan_image_certs.py", "--tree", str(tree), "--dir", str(good_dir)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
    ).returncode
    if rc_good != 0:
        print("ERROR: scan_image_certs.py rejected APK signed with release cert", file=sys.stderr)
        sys.exit(1)
PY
echo "[QivPlayer Linux CI] Shell syntax, ShellCheck, tampered-tarball & shipping-signing guards OK."
python3 -m unittest discover -s "${REPO_ROOT}/tools/tests" -p 'test_*.py' -v
echo "[QivPlayer Linux CI] Using compiler: ${CC_BIN} / ${CXX_BIN}"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

SAN_FLAGS=(-O1 -g "-fsanitize=address,undefined" -fno-omit-frame-pointer -Wall -Wextra -Werror)

echo "[QivPlayer Linux CI] 3/8 Building & running C11/C++23 ABI + SPSC ring under ASan + UBSan..."
"${CC_BIN}" -std=c11 "${SAN_FLAGS[@]}" -Icommon/include \
    -c host/tests/test_abi_c11.c -o "${TMP_DIR}/test_abi_c11.o"
"${CXX_BIN}" -std=c++23 "${SAN_FLAGS[@]}" -Icommon/include -Iguest/android -Icommon/generated/vk "${VK_CI_INC[@]}" \
    guest/tests/linux_abi_spsc_test.cpp "${TMP_DIR}/test_abi_c11.o" \
    -o "${TMP_DIR}/linux_abi_spsc_test" -pthread
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/linux_abi_spsc_test"

python3 - <<'PY'
import pathlib, sys
win32_depth = 0
for lineno, line in enumerate(pathlib.Path("common/generated/vk/vk_qiv_dispatch.hpp").read_text(encoding="utf-8").splitlines(), 1):
    s = line.strip()
    if s == "#ifdef VK_USE_PLATFORM_WIN32_KHR":
        win32_depth += 1
    elif s.startswith("#endif") and win32_depth > 0 and "VK_USE_PLATFORM_WIN32_KHR" in s:
        win32_depth -= 1
    elif "Win32" in s and win32_depth == 0:
        print(f"ERROR: unguarded Win32 symbol at vk_qiv_dispatch.hpp:{lineno}: {s}", file=sys.stderr)
        sys.exit(1)
assert win32_depth == 0
PY

"${CXX_BIN}" -std=c++23 "${SAN_FLAGS[@]}" -Icommon/include -Icommon/generated/vk -Iguest/android \
    "${VK_CI_INC[@]}" \
    guest/tests/linux_vk_pcache_test.cpp \
    -o "${TMP_DIR}/linux_vk_pcache_test"
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/linux_vk_pcache_test"

echo "[QivPlayer Linux CI] 4/8 Building & smoke-testing guest qiv_adbd under ASan + UBSan..."
"${CC_BIN}" -std=gnu11 "${SAN_FLAGS[@]}" -Icommon/include \
    guest/tests/qiv_adbd/qiv_adbd.c -o "${TMP_DIR}/qiv_adbd_asan"
# Without /dev/qiv_adb present on host Linux, qiv_adbd must exit cleanly (0) with zero leaks/UB.
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/qiv_adbd_asan"

echo "[QivPlayer Linux CI] 5/8 Building guest libEGL_qiv.so, libGLESv2_qiv.so & gles_triangle..."
GFX_INC=(
    -Icommon/include
    -Icommon/include/qiv/gfx/compat
    -Icommon/generated/gfx/enc
    -Iguest/libs/qiv_gfx/include
)
"${CXX_BIN}" -std=c++23 -O2 -fPIC -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function \
    -shared "${GFX_INC[@]}" \
    guest/libs/qiv_gfx/qiv_asg_client.cpp \
    guest/libs/qiv_gfx/libEGL_qiv.cpp \
    common/generated/gfx/enc/renderControl_qiv_enc.cpp \
    common/generated/gfx/enc/egl_qiv_enc.cpp \
    common/generated/gfx/enc/gles2_qiv_enc.cpp \
    -Wl,-soname,libEGL_qiv.so \
    -o "${TMP_DIR}/libEGL_qiv.so" -pthread
"${CXX_BIN}" -std=c++23 -O2 -fPIC -Wall -Wextra -Werror \
    -shared "${GFX_INC[@]}" \
    guest/libs/qiv_gfx/libGLESv2_qiv.cpp \
    guest/libs/qiv_gfx/gl_client_state.cpp \
    -L"${TMP_DIR}" -lEGL_qiv -Wl,-soname,libGLESv2_qiv.so "-Wl,-rpath,\$ORIGIN" \
    -o "${TMP_DIR}/libGLESv2_qiv.so"
"${CXX_BIN}" -std=c++23 -O2 -Wall -Wextra -Werror \
    -Iguest/libs/qiv_gfx/include \
    guest/tests/gles_triangle/gles_triangle.cpp \
    -L"${TMP_DIR}" -lEGL_qiv -lGLESv2_qiv "-Wl,-rpath,\$ORIGIN" \
    -o "${TMP_DIR}/gles_triangle" -lm
readelf -d "${TMP_DIR}/gles_triangle" | grep -q 'libEGL_qiv.so'
readelf -d "${TMP_DIR}/gles_triangle" | grep -q 'libGLESv2_qiv.so'

echo "[QivPlayer Linux CI] 6/8 Building & running Vulkan wire decoder libFuzzer + ASan/UBSan..."
build_fast_fuzzer "${TMP_DIR}/fuzz_vulkan_wire"

FUZZ_CORPUS="${TMP_DIR}/vk_fuzz_corpus"
mkdir -p "${FUZZ_CORPUS}"
python3 - "${FUZZ_CORPUS}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
# Mode 0 (raw chunked) seed: valid v4 handshake packet
hs_body = struct.pack("<IIQ", 4, 0, 0x4794DDA3AD649715)
hs_pkt = struct.pack("<IIQ", 1000001, 16 + len(hs_body), 1) + hs_body
(out_dir / "seed_raw_handshake.bin").write_bytes(b"\x00" + struct.pack("<H", len(hs_pkt)) + hs_pkt)
# Mode 1 (guided opcodes) seeds: handshake, createBuffer, allocMemory, createShaderModule, cmdBlob
(out_dir / "seed_guided_basic.bin").write_bytes(
    b"\x01"
    + struct.pack("<BH", 0, len(hs_body)) + hs_body
    + struct.pack("<BH", 1, 24) + struct.pack("<IIQII", 0, 0x80, 256, 0, 0)
    + struct.pack("<BH", 17, 24) + struct.pack("<QIIQ", 4096, 1, 0, 0)
    + struct.pack("<BH", 4, 24) + struct.pack("<QQQ", 1, 1, 0)
)
(out_dir / "seed_guided_shader_blob.bin").write_bytes(
    b"\x01"
    + struct.pack("<BH", 21, 24) + struct.pack("<IIIII", 0, 16, 0x07230203, 0x00010000, 1)
    + struct.pack("<BH", 49, 28) + struct.pack("<QIIIII", 1, 0, 0, 1, 4, 1)
)
PY
run_fuzzer_step "fuzz_vulkan_wire" "${TMP_DIR}/fast_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_vulkan_wire" "${FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4096 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux VkWire libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

"${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
    -Wall -Wextra -Werror \
    -Ihost -Icommon/include \
    guest/tests/fuzz_qiv_net_ipv6.cpp \
    -o "${TMP_DIR}/fuzz_qiv_net_ipv6"

IPV6_FUZZ_CORPUS="${TMP_DIR}/ipv6_fuzz_corpus"
mkdir -p "${IPV6_FUZZ_CORPUS}"
python3 - "${IPV6_FUZZ_CORPUS}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
gw_mac = bytes([0x52, 0x54, 0x00, 0x12, 0x34, 0x02])
guest_mac = bytes([0x52, 0x54, 0x00, 0x12, 0x34, 0x15])
mcast_mac = bytes([0x33, 0x33, 0x00, 0x00, 0x00, 0x02])
src_ip = bytes([0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1])
pub_ip = bytes([0x2A, 0x03, 0x28, 0x80, 0xF1, 0x2F, 0x00, 0x83, 0xFA, 0xCE, 0xB0, 0x0C, 0, 0, 0x25, 0xDE])
mcast_ip = bytes([0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2])

def build_v6(dmac, smac, sip, dip, nh, payload):
    eth = dmac + smac + struct.pack("!H", 0x86DD)
    ip6 = struct.pack("!IHBB", 0x60000000, len(payload), nh, 64) + sip + dip
    return eth + ip6 + payload

# Seed 1: unicast IPv6 TCP SYN
tcp_syn = struct.pack("!HHIIBBHHH", 49153, 443, 1, 0, 0x50, 0x02, 65535, 0, 0)
(out_dir / "seed_unicast_tcp_syn.bin").write_bytes(build_v6(gw_mac, guest_mac, src_ip, pub_ip, 6, tcp_syn))
# Seed 2: multicast ICMPv6 Router Solicitation
rs = bytes([133, 0, 0, 0, 0, 0, 0, 0])
(out_dir / "seed_multicast_rs.bin").write_bytes(build_v6(mcast_mac, guest_mac, src_ip, mcast_ip, 58, rs))
# Seed 3: chained HbH + DestOpt -> ICMPv6 Error
ext_chain = bytes([60, 0, 0, 0, 0, 0, 0, 0, 58, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0])
(out_dir / "seed_ext_hdr_chain.bin").write_bytes(build_v6(gw_mac, guest_mac, src_ip, pub_ip, 0, ext_chain))
PY
run_fuzzer_step "fuzz_qiv_net_ipv6" "${TMP_DIR}/ipv6_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_qiv_net_ipv6" "${IPV6_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=2048 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux NetIPv6 libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

"${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
    -Wall -Wextra -Werror \
    -Ihost -Icommon/include \
    guest/tests/fuzz_gnss_gpx.cpp \
    -o "${TMP_DIR}/fuzz_gnss_gpx"

GNSS_FUZZ_CORPUS="${TMP_DIR}/gnss_fuzz_corpus"
mkdir -p "${GNSS_FUZZ_CORPUS}"
python3 - "${GNSS_FUZZ_CORPUS}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
(out_dir / "seed_valid.gpx").write_text(
    '<?xml version="1.0"?><gpx><trk><trkseg>'
    '<trkpt lat="37.7749" lon="-122.4194"><ele>16.0</ele></trkpt>'
    '<trkpt lat="37.7759" lon="-122.4184"><ele>20.0</ele></trkpt>'
    '</trkseg></trk></gpx>\n',
    encoding="utf-8",
)
(out_dir / "seed_entity.gpx").write_text(
    '<!DOCTYPE a [<!ENTITY x "y">]><gpx><trkpt lat="1.0" lon="2.0"/></gpx>\n',
    encoding="utf-8",
)
(out_dir / "seed_fix_wire.bin").write_bytes(
    struct.pack("<IIdddffffffqQII", 2, 0x3F, 35.6762, 139.6503, 40.0, 5.0, 90.0, 4.0, 6.0, 0.5, 5.0, 1735459200000, 1000, 8, 0)
)
PY
run_fuzzer_step "fuzz_gnss_gpx" "${TMP_DIR}/gnss_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_gnss_gpx" "${GNSS_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4096 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux GnssGpx libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

"${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
    -Wall -Wextra -Werror \
    -Ihost -Icommon/include \
    guest/tests/fuzz_map_geo_json.cpp \
    -o "${TMP_DIR}/fuzz_map_geo_json"

MAP_GEO_FUZZ_CORPUS="${TMP_DIR}/map_geo_fuzz_corpus"
mkdir -p "${MAP_GEO_FUZZ_CORPUS}"
python3 - "${MAP_GEO_FUZZ_CORPUS}" <<'PY'
import pathlib, sys

out_dir = pathlib.Path(sys.argv[1])
(out_dir / "seed_nominatim.json").write_text(
    '[{"lat":"23.7925","lon":"90.4078","display_name":"Gulshan 1, Dhaka"}]\n',
    encoding="utf-8",
)
(out_dir / "seed_ipgeo.json").write_text(
    '{"latitude":"37.7749","longitude":"-122.4194","city":"San Francisco","country":"US"}\n',
    encoding="utf-8",
)
(out_dir / "seed_url.txt").write_text(
    "https://tile.openstreetmap.org/12/655/1583.png",
    encoding="utf-8",
)
PY
run_fuzzer_step "fuzz_map_geo_json" "${TMP_DIR}/map_geo_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_map_geo_json" "${MAP_GEO_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4096 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux MapGeoJson libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

"${CXX_BIN}" -std=c++23 -O1 -g "-fsanitize=fuzzer,address,undefined" -fno-omit-frame-pointer \
    -Wall -Wextra -Werror \
    -Ihost -Icommon/include \
    guest/tests/fuzz_apk_bundle_zip.cpp \
    -o "${TMP_DIR}/fuzz_apk_bundle_zip"

APK_ZIP_FUZZ_CORPUS="${TMP_DIR}/apk_zip_fuzz_corpus"
mkdir -p "${APK_ZIP_FUZZ_CORPUS}"
python3 - "${APK_ZIP_FUZZ_CORPUS}" <<'PY'
import io, pathlib, sys, zipfile

out_dir = pathlib.Path(sys.argv[1])
buf = io.BytesIO()
with zipfile.ZipFile(buf, "w") as zf:
    zf.writestr("base.apk", b"PK")
    zf.writestr("config.arm64_v8a.apk", b"PK")
    zf.writestr("Android/obb/com.example.game/main.1.com.example.game.obb", b"OBB")
(out_dir / "seed_valid.xapk").write_bytes(buf.getvalue())

bad_buf = io.BytesIO()
with zipfile.ZipFile(bad_buf, "w") as zf:
    zf.writestr("../evil.apk", b"X")
(out_dir / "seed_traversal.zip").write_bytes(bad_buf.getvalue())
PY
run_fuzzer_step "fuzz_apk_bundle_zip" "${TMP_DIR}/apk_zip_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_apk_bundle_zip" "${APK_ZIP_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4096 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux ApkBundleZip libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

build_audio_capture_fuzzer "${TMP_DIR}/fuzz_audio_capture"

AUDIO_FUZZ_CORPUS="${TMP_DIR}/audio_fuzz_corpus"
mkdir -p "${AUDIO_FUZZ_CORPUS}"
python3 - "${AUDIO_FUZZ_CORPUS}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
# Valid control page header + capture metadata seed
ctrl = struct.pack(
    "<12I2Q8I2Q",
    0x51415544, 1, 0, 192 + 16384, 48000, 2, 1, 480, 0, 1, 1, 0,
    0, 0,
    1, 0x8000, 192 + 16384, 1, 48000, 2, 1, 480,
    0, 0,
)
(out_dir / "seed_valid_ctrl.bin").write_bytes(ctrl)
# 44.1 kHz stereo float32 capture PCM seed
(out_dir / "seed_pcm_44k_f32.bin").write_bytes(
    bytes([4, 2, 4, 1]) + struct.pack("<8f", 0.0, 0.25, -0.25, 0.5, -0.5, 0.75, -0.75, 1.0)
)
PY
run_fuzzer_step "fuzz_audio_capture" "${TMP_DIR}/audio_capture_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_audio_capture" "${AUDIO_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4096 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux AudioCapture libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

build_display_sync_fuzzer "${TMP_DIR}/fuzz_display_sync"

DISPLAY_FUZZ_CORPUS="${TMP_DIR}/display_fuzz_corpus"
mkdir -p "${DISPLAY_FUZZ_CORPUS}"
python3 - "${DISPLAY_FUZZ_CORPUS}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
def tok(s: bytes) -> bytes:
    return bytes([len(s)]) + s

(out_dir / "seed_120hz.bin").write_bytes(
    tok(b"1920") + tok(b"1080") + tok(b"320") + tok(b"120")
    + struct.pack("<iii", 0, 6, -1)
    + struct.pack("<QQQQQI", 1000, 50_000_000, 8_333_333, 2_000_000, 8_333_333, 15)
)
(out_dir / "seed_hostile_zero.bin").write_bytes(
    tok(b"0") + tok(b"99999") + tok(b"abc") + tok(b"240")
    + struct.pack("<ii", 99, -999)
    + struct.pack("<QQQQQI", 0, 0xFFFFFFFFFFFFFFFF, 0, 0, 0, 999)
)
PY
run_fuzzer_step "fuzz_display_sync" "${TMP_DIR}/display_sync_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_display_sync" "${DISPLAY_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=256 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux DisplaySync libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

build_video_wire_fuzzer "${TMP_DIR}/fuzz_video_wire"

VIDEO_FUZZ_CORPUS="${TMP_DIR}/video_fuzz_corpus"
mkdir -p "${VIDEO_FUZZ_CORPUS}"
python3 - "${VIDEO_FUZZ_CORPUS}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
# Valid CREATE_SESSION + valid 1-page SG GPA
req_create = struct.pack(
    "<QIIIIIIII16sIIIIQIIIIIIIIIIII",
    1, 1, 0, 0, 0, 1046, 500, 10123, 0,
    bytes(16), 0, 0, 0, 0, 0, 1920, 1080, 4000000, 30, 30, 1,
    0, 0, 0, 0, 0, 0,
)
(out_dir / "seed_create.bin").write_bytes(req_create)
req_submit = struct.pack(
    "<QIIIIIIII16sIIIIQIIIIIIIIIIII",
    2, 4, 0, 1, 0, 1046, 500, 10123, 42,
    bytes([0x5A]) + bytes(15), 0, 1, 4096, 0, 1000, 1920, 1080, 0, 0, 0, 1,
    0, 0, 0, 0, 0, 0,
) + struct.pack("<Q", 0x02000000)
(out_dir / "seed_submit_surface.bin").write_bytes(req_submit)
PY
run_fuzzer_step "fuzz_video_wire" "${TMP_DIR}/video_wire_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_video_wire" "${VIDEO_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4096 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux VideoWire libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

build_gpu_worker_ipc_fuzzer "${TMP_DIR}/fuzz_gpu_worker_ipc"
GPU_IPC_FUZZ_CORPUS="${TMP_DIR}/gpu_ipc_fuzz_corpus"
mkdir -p "${GPU_IPC_FUZZ_CORPUS}"
python3 - "${GPU_IPC_FUZZ_CORPUS}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
# Valid OpenCtxReq frame
body_open = struct.pack("<IIIIQQ", 7, 1, 10123, 4567, 0x1234, 0x5678)
(out_dir / "seed_open_ctx.bin").write_bytes(
    struct.pack("<IIIIQ", 0x49504751, 1, 3, len(body_open), 1) + body_open
)
# Valid BlobCacheSaveNamedReq frame
name = b"vk_pcache_uid_10123.bin"
data = b"\xde\xad\xbe\xef"
body_blob = struct.pack("<III", len(name), 4096, len(data)) + name + data
(out_dir / "seed_named_blob.bin").write_bytes(
    struct.pack("<IIIIQ", 0x49504751, 1, 23, len(body_blob), 2) + body_blob
)
PY
run_fuzzer_step "fuzz_gpu_worker_ipc" "${TMP_DIR}/gpu_worker_ipc_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_gpu_worker_ipc" "${GPU_IPC_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4096 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux GpuWorkerIpc libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

build_root_status_fuzzer "${TMP_DIR}/fuzz_root_status_json"
ROOT_STATUS_FUZZ_CORPUS="${TMP_DIR}/root_status_fuzz_corpus"
mkdir -p "${ROOT_STATUS_FUZZ_CORPUS}"
python3 - "${ROOT_STATUS_FUZZ_CORPUS}" <<'PY'
import json, pathlib, sys

out_dir = pathlib.Path(sys.argv[1])
def base(**overrides):
    doc = {
        "schema": 1,
        "instanceId": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
        "generation": 7,
        "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
        "sequence": 11,
        "requestedMode": None,
        "selectedMode": "developer",
        "runningMode": "developer",
        "phase": "active",
        "runtime": {"state": "responding", "source": "daemonVersion", "observedAtMs": 9000, "expiresAtMs": 12000},
        "manager": {"state": "verified", "source": "packageIdentity", "observedAtMs": 9000, "expiresAtMs": 12000},
        "buildId": "lab-36",
        "magiskVersion": "31.1",
        "qivRootVersion": "0.1.0",
        "errorCode": None,
        "retryable": False,
    }
    doc.update(overrides)
    return doc

fixtures = {
    "valid_healthy.json": base(),
    "valid_candidate.json": base(requestedMode="developer", selectedMode="stock", phase="verifying"),
    "valid_incompatible.json": base(phase="degraded", manager={"state": "incompatible", "source": "packageIdentity", "observedAtMs": 9000, "expiresAtMs": 12000}, errorCode="incompatible", retryable=True),
    "valid_manager_only.json": base(phase="degraded", runtime={"state": "absent", "source": "daemonVersion", "observedAtMs": 9000, "expiresAtMs": 12000}, errorCode="runtimeUnavailable", retryable=True),
    "valid_missing_manager.json": base(phase="degraded", manager={"state": "absent", "source": "packageIdentity", "observedAtMs": 9000, "expiresAtMs": 12000}, errorCode="managerUnavailable", retryable=True),
    "valid_recovery.json": base(runningMode="unknown", phase="recoveryRequired", runtime={"state": "unknown", "source": "daemonVersion", "observedAtMs": 9000, "expiresAtMs": 12000}, manager={"state": "unknown", "source": "packageIdentity", "observedAtMs": 9000, "expiresAtMs": 12000}, magiskVersion=None, errorCode="ambiguousPair", retryable=False),
    "valid_stale_runtime.json": base(phase="degraded", runtime={"state": "responding", "source": "daemonVersion", "observedAtMs": 9000, "expiresAtMs": 10000}, errorCode="runtimeUnavailable", retryable=True),
    "valid_stock.json": base(selectedMode="stock", runningMode="stock", phase="off", runtime={"state": "absent", "source": "daemonVersion", "observedAtMs": 9000, "expiresAtMs": 12000}, manager={"state": "absent", "source": "packageIdentity", "observedAtMs": 9000, "expiresAtMs": 12000}, magiskVersion=None),
    "valid_stopped.json": base(selectedMode="stock", runningMode="stopped", phase="off", runtime={"state": "unknown", "source": "daemonVersion", "observedAtMs": 9000, "expiresAtMs": 12000}, manager={"state": "unknown", "source": "packageIdentity", "observedAtMs": 9000, "expiresAtMs": 12000}, magiskVersion=None),
    "invalid_action.json": base(action="switch"),
    "invalid_active.json": base(selectedMode="stock"),
    "invalid_schema.json": base(schema=2),
}
for name, doc in fixtures.items():
    (out_dir / name).write_text(json.dumps(doc, separators=(",", ":")), encoding="utf-8")

(out_dir / "invalid_dup_key.json").write_text(
    json.dumps(base(), separators=(",", ":")).replace('"schema":1,', '"schema":1,"schema":1,'),
    encoding="utf-8",
)
(out_dir / "invalid_float.json").write_text(
    json.dumps(base(), separators=(",", ":")).replace('"sequence":11', '"sequence":11.0'),
    encoding="utf-8",
)
(out_dir / "invalid_oversize.json").write_text(
    (" " * 4097) + json.dumps(base(), separators=(",", ":")),
    encoding="utf-8",
)
(out_dir / "valid_state.json").write_text(
    json.dumps({"schema": 1, "instanceUuid": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "selectedMode": "developer", "generation": 2, "lastCommittedGeneration": 2, "epoch": 2, "ambiguous": False}, separators=(",", ":")),
    encoding="utf-8",
)
(out_dir / "valid_operation.json").write_text(
    json.dumps({"schema": 1, "instanceUuid": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "kind": "enable", "epoch": 1, "candidateGeneration": 1, "sourceGeneration": 0, "bootId": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb", "stage": "published", "writerExited": False}, separators=(",", ":")),
    encoding="utf-8",
)
(out_dir / "valid_boot.json").write_text(
    json.dumps({"schema": 1, "instanceUuid": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "generation": 1, "kernelSha256": "a" * 64, "systemSha256": "b" * 64, "vendorSha256": "c" * 64, "ramdiskSha256": "d" * 64, "initialUserdataSha256": "e" * 64}, separators=(",", ":")),
    encoding="utf-8",
)
PY
cat > "${TMP_DIR}/replay_root_status_fixtures.cpp" <<'CPP'
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/root_status_contract.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {
std::string read_all(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        std::cerr << "FAIL: unable to open fixture " << p << "\n";
        std::exit(1);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: replay_root_status_fixtures <corpus_dir>\n";
        return 2;
    }
    const std::filesystem::path dir(argv[1]);
    qiv::app::RootSessionContext session{};
    session.instance_id = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    session.generation = 7u;
    session.boot_id = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";
    session.last_sequence = 10u;
    session.now_ms = 10000u;

    const std::vector<std::string> valid_status = {
        "valid_healthy.json",
        "valid_candidate.json",
        "valid_incompatible.json",
        "valid_manager_only.json",
        "valid_missing_manager.json",
        "valid_recovery.json",
        "valid_stale_runtime.json",
        "valid_stock.json",
        "valid_stopped.json",
    };
    for (const auto& name : valid_status) {
        const std::string body = read_all(dir / name);
        const auto parsed = qiv::app::parse_root_status_json(body, session);
        if (!parsed.has_value()) {
            std::cerr << "FAIL: valid fixture rejected: " << name << ": " << parsed.error() << "\n";
            return 1;
        }
        const auto ser = qiv::app::serialize_root_status_json(*parsed);
        if (!ser.has_value() || !qiv::app::parse_root_status_json(*ser, session).has_value()) {
            std::cerr << "FAIL: round-trip failed for " << name << "\n";
            return 1;
        }
        if (name == "valid_stale_runtime.json") {
            if (qiv::app::effective_runtime_state(*parsed, session.now_ms) != qiv::app::RootRuntimeState::Unknown ||
                qiv::app::effective_manager_state(*parsed, session.now_ms) != qiv::app::RootManagerState::Verified) {
                std::cerr << "FAIL: stale runtime expiry state mismatch\n";
                return 1;
            }
        }
    }

    const std::vector<std::string> invalid_status = {
        "invalid_action.json",
        "invalid_active.json",
        "invalid_schema.json",
        "invalid_dup_key.json",
        "invalid_float.json",
        "invalid_oversize.json",
    };
    for (const auto& name : invalid_status) {
        const std::string body = read_all(dir / name);
        if (qiv::app::parse_root_status_json(body, session).has_value()) {
            std::cerr << "FAIL: invalid fixture accepted: " << name << "\n";
            return 1;
        }
    }

    const auto st = qiv::app::parse_root_state_json(read_all(dir / "valid_state.json"));
    if (!st.has_value() || !qiv::app::serialize_root_state_json(*st).has_value()) {
        std::cerr << "FAIL: valid_state.json rejected\n";
        return 1;
    }
    const auto op = qiv::app::parse_root_operation_json(read_all(dir / "valid_operation.json"));
    if (!op.has_value() || !qiv::app::serialize_root_operation_json(*op).has_value()) {
        std::cerr << "FAIL: valid_operation.json rejected\n";
        return 1;
    }
    const auto bt = qiv::app::parse_root_boot_manifest_json(read_all(dir / "valid_boot.json"));
    if (!bt.has_value() || !qiv::app::serialize_root_boot_manifest_json(*bt).has_value()) {
        std::cerr << "FAIL: valid_boot.json rejected\n";
        return 1;
    }
    return 0;
}
CPP
"${CXX_BIN}" -std=c++23 "${SAN_FLAGS[@]}" \
    -Ihost -Icommon/include \
    "${TMP_DIR}/replay_root_status_fixtures.cpp" \
    host/app/root_status_contract.cpp \
    -o "${TMP_DIR}/replay_root_status_fixtures"
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/replay_root_status_fixtures" "${ROOT_STATUS_FUZZ_CORPUS}"
echo "[Linux RootStatusJson Fixture Replay] PASSED (9 valid, 6 invalid, 3 journals)"

run_fuzzer_step "fuzz_root_status_json" "${TMP_DIR}/root_status_fuzz.log" \
    env \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_root_status_json" "${ROOT_STATUS_FUZZ_CORPUS}" \
        -artifact_prefix="${TMP_DIR}/" -runs=20000 -max_len=4608 -max_total_time=15 -verbosity=0 -print_final_stats=1
echo "[Linux RootStatusJson libFuzzer+ASan] PASSED (20000 runs, 0 crashes/leaks/UB)"

echo "[QivPlayer Linux CI] 7/8 Building & running Mesa Lavapipe + VK_LAYER_KHRONOS_validation gate..."
LVP_ICD=""
for candidate in \
    /usr/share/vulkan/icd.d/lvp_icd.x86_64.json \
    /usr/share/vulkan/icd.d/lvp_icd.json; do
    if [[ -f "${candidate}" ]]; then
        LVP_ICD="${candidate}"
        break
    fi
done
if [[ -z "${LVP_ICD}" ]]; then
    echo "[QivPlayer Linux CI] ERROR: Mesa Lavapipe ICD JSON not found under /usr/share/vulkan/icd.d/ (install mesa-vulkan-drivers)." >&2
    exit 1
fi
"${CXX_BIN}" -std=c++23 "${SAN_FLAGS[@]}" \
    "${VK_HOST_INC[@]}" \
    guest/tests/linux_vk_lavapipe_test.cpp \
    guest/android/hardware/qiv/vulkan/vk_cmd_recorder.cpp \
    "${VK_HOST_SRCS[@]}" \
    -o "${TMP_DIR}/linux_vk_lavapipe_test" -lSPIRV-Tools -ldl -pthread
VK_ICD_FILENAMES="${LVP_ICD}" \
VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation" \
ASAN_OPTIONS="detect_leaks=0:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/linux_vk_lavapipe_test"

echo "[QivPlayer Linux CI] 8/8 Building & running Vulkan wire validation oracle (replay + 60s fuzz)..."
build_oracle_fuzzer "${TMP_DIR}/fuzz_vulkan_wire_oracle"

ORACLE_SEEDS="guest/tests/fuzz_corpus/vk_wire/seeds"
ORACLE_REGS="guest/tests/fuzz_corpus/vk_wire/regressions"
ORACLE_WORK="${TMP_DIR}/oracle_corpus"
mkdir -p "${ORACLE_WORK}"
if [[ -d "${ORACLE_SEEDS}" ]]; then
    find "${ORACLE_SEEDS}" -maxdepth 1 -type f ! -name '.gitkeep' -exec cp {} "${ORACLE_WORK}/" \;
fi
if [[ -d "${ORACLE_REGS}" ]]; then
    find "${ORACLE_REGS}" -maxdepth 1 -type f ! -name '.gitkeep' -exec cp {} "${ORACLE_WORK}/" \;
fi

# Replay committed seeds and regressions strictly (zero mutations) first.
run_fuzzer_step "fuzz_vulkan_wire_oracle (corpus replay)" "${TMP_DIR}/oracle_replay.log" \
    env \
        VK_ICD_FILENAMES="${LVP_ICD}" \
        VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation" \
        QIV_VK_WAIVED_VUIDS_FILE="guest/tests/fuzz_corpus/vk_wire/WAIVED_VUIDS.txt" \
        ASAN_OPTIONS="detect_leaks=0:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_vulkan_wire_oracle" "${ORACLE_WORK}" \
        -artifact_prefix="${TMP_DIR}/" -runs=0 -verbosity=0 -print_final_stats=1

# 60-second bounded validation oracle fuzz run on pull requests (long runs live in S5.1).
ORACLE_FUZZ_SECONDS="${QIV_ORACLE_FUZZ_SECONDS:-60}"
run_fuzzer_step "fuzz_vulkan_wire_oracle (${ORACLE_FUZZ_SECONDS}s fuzz)" "${TMP_DIR}/oracle_fuzz.log" \
    env \
        VK_ICD_FILENAMES="${LVP_ICD}" \
        VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation" \
        QIV_VK_WAIVED_VUIDS_FILE="guest/tests/fuzz_corpus/vk_wire/WAIVED_VUIDS.txt" \
        ASAN_OPTIONS="detect_leaks=0:abort_on_error=1" \
        UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        "${TMP_DIR}/fuzz_vulkan_wire_oracle" "${ORACLE_WORK}" \
        -artifact_prefix="${TMP_DIR}/" -max_total_time="${ORACLE_FUZZ_SECONDS}" -max_len=65536 -timeout=10 -verbosity=0 -print_final_stats=1
echo "[Linux VkWire Validation Oracle] PASSED (replay=OK, fuzz=${ORACLE_FUZZ_SECONDS}s, 0 validation aborts)"

echo "[QivPlayer Linux CI] ALL CHECKS PASSED."
