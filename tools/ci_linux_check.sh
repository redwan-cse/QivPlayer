#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Runs on GitHub Actions `ubuntu-latest` and locally via WSL2 Ubuntu:
#   1. Repository SPDX license boundary, ADB loopback security, and LF hygiene
#   2. Shell script syntax check (`bash -n`)
#   3. Portable C11/C++23 ABI + SPSC ring multi-threaded tests under ASan + UBSan
#   4. Guest `qiv_adbd.c` compile & clean-exit check under ASan + UBSan
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${REPO_ROOT}"

echo "[QivPlayer Linux CI] 1/4 Running repository hygiene & SPDX boundary checks..."
python3 tools/check_hygiene.py

echo "[QivPlayer Linux CI] 2/4 Checking shell script syntax & ShellCheck..."
SH_FILES=(
    guest/kernel/scripts/*.sh
    guest/tests/*.sh
    guest/tests/initramfs/*.sh
    guest/tests/initramfs/init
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

echo "[QivPlayer Linux CI] 3/4 Building & running C11/C++23 ABI + SPSC ring under ASan + UBSan..."
"${CC_BIN}" -std=c11 "${SAN_FLAGS[@]}" -Icommon/include \
    -c host/tests/test_abi_c11.c -o "${TMP_DIR}/test_abi_c11.o"
"${CXX_BIN}" -std=c++23 "${SAN_FLAGS[@]}" -Icommon/include \
    guest/tests/linux_abi_spsc_test.cpp "${TMP_DIR}/test_abi_c11.o" \
    -o "${TMP_DIR}/linux_abi_spsc_test" -pthread
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/linux_abi_spsc_test"

echo "[QivPlayer Linux CI] 4/4 Building & smoke-testing guest qiv_adbd under ASan + UBSan..."
"${CC_BIN}" -std=gnu11 "${SAN_FLAGS[@]}" -Icommon/include \
    guest/tests/qiv_adbd/qiv_adbd.c -o "${TMP_DIR}/qiv_adbd_asan"
# Without /dev/qiv_adb present on host Linux, qiv_adbd must exit cleanly (0) with zero leaks/UB.
ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
    "${TMP_DIR}/qiv_adbd_asan"

echo "[QivPlayer Linux CI] ALL CHECKS PASSED."
