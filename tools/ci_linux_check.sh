#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Runs on GitHub Actions `ubuntu-latest` and locally via WSL2 Ubuntu:
#   1. Repository SPDX license boundary, ADB loopback security, and LF hygiene
#   2. Shell script syntax check (`bash -n`)
#   3. Portable C11/C++23 ABI + SPSC ring multi-threaded tests under ASan + UBSan
#   4. Guest `qiv_adbd.c` compile & clean-exit check under ASan + UBSan
#   5. Guest `libEGL_qiv.so`, `libGLESv2_qiv.so`, and `gles_triangle` build & ELF linkage check
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${REPO_ROOT}"

echo "[QivPlayer Linux CI] 1/5 Running repository hygiene & SPDX boundary checks..."
python3 tools/check_hygiene.py

echo "[QivPlayer Linux CI] 2/5 Checking shell script syntax & ShellCheck..."
SH_FILES=(
    guest/kernel/scripts/*.sh
    guest/initramfs/*.sh
    guest/tests/*.sh
    guest/tests/initramfs/*.sh
    guest/tests/initramfs/init
    guest/android/device/qiv/qivplayer/*.sh
    guest/android/patches/adbd/*.sh
    guest/android/patches/audio/*.sh
    guest/android/patches/camera/*.sh
    guest/android/patches/digitalis/*.sh
    guest/android/patches/framework/*.sh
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
echo "[QivPlayer Linux CI] Shell syntax & ShellCheck OK."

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
fi
echo "[QivPlayer Linux CI] Using compiler: ${CC_BIN} / ${CXX_BIN}"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

SAN_FLAGS=(-O1 -g "-fsanitize=address,undefined" -fno-omit-frame-pointer -Wall -Wextra -Werror)

echo "[QivPlayer Linux CI] 3/5 Building & running C11/C++23 ABI + SPSC ring under ASan + UBSan..."
"${CC_BIN}" -std=c11 "${SAN_FLAGS[@]}" -Icommon/include \
    -c host/tests/test_abi_c11.c -o "${TMP_DIR}/test_abi_c11.o"
"${CXX_BIN}" -std=c++23 "${SAN_FLAGS[@]}" -Icommon/include \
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

VK_CI_INC=()
if [[ -f /usr/include/vulkan/vulkan.h ]]; then
    VK_CI_INC+=(-isystem /usr/include)
elif [[ -f ../qiv-deps/gfxstream/third_party/vulkan/include/vulkan/vulkan.h ]]; then
    VK_CI_INC+=(-isystem ../qiv-deps/gfxstream/third_party/vulkan/include)
fi
"${CXX_BIN}" -std=c++23 "${SAN_FLAGS[@]}" -Icommon/include -Icommon/generated/vk -Iguest/android \
    "${VK_CI_INC[@]}" \
    guest/tests/linux_vk_pcache_test.cpp \
    -o "${TMP_DIR}/linux_vk_pcache_test"
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/linux_vk_pcache_test"

echo "[QivPlayer Linux CI] 4/5 Building & smoke-testing guest qiv_adbd under ASan + UBSan..."
"${CC_BIN}" -std=gnu11 "${SAN_FLAGS[@]}" -Icommon/include \
    guest/tests/qiv_adbd/qiv_adbd.c -o "${TMP_DIR}/qiv_adbd_asan"
# Without /dev/qiv_adb present on host Linux, qiv_adbd must exit cleanly (0) with zero leaks/UB.
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/qiv_adbd_asan"

echo "[QivPlayer Linux CI] 5/5 Building guest libEGL_qiv.so, libGLESv2_qiv.so & gles_triangle..."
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

echo "[QivPlayer Linux CI] ALL CHECKS PASSED."
