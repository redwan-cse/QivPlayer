#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Syncs pinned DigitalisX64 ARM64->x86_64 Berberis binary translation (Apache-2.0)
# strictly out-of-tree into /mnt/wsl/aosp/src/frameworks/libs/binary_translation on NVMe.
set -euo pipefail

AOSP_ROOT="${AOSP_ROOT:-/mnt/wsl/aosp}"
DIGITALIS_REPO="${DIGITALIS_REPO:-https://github.com/DigitalisX64/platform_frameworks_libs_binary_translation.git}"
DIGITALIS_BRANCH="${DIGITALIS_BRANCH:-android16}"
DIGITALIS_COMMIT="${DIGITALIS_COMMIT:-66b3fa60c507b98b226593b18c94787859d77de3}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --aosp-root) AOSP_ROOT="$2"; shift 2 ;;
        --commit) DIGITALIS_COMMIT="$2"; shift 2 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

AOSP_SRC="${AOSP_ROOT}/src"
BT_DIR="${AOSP_SRC}/frameworks/libs/binary_translation"

if [[ ! -d "${AOSP_SRC}/build/make" ]]; then
    echo "[QivPlayer Digitalis] ERROR: AOSP source tree not found at ${AOSP_SRC}." >&2
    exit 1
fi

if [[ -d "${BT_DIR}/.git" ]]; then
    CUR_SHA="$(git -C "${BT_DIR}" rev-parse HEAD 2>/dev/null || true)"
    if [[ "${CUR_SHA}" == "${DIGITALIS_COMMIT}" ]]; then
        echo "[QivPlayer Digitalis] Already at pinned commit ${DIGITALIS_COMMIT}."
        git -C "${BT_DIR}" checkout -- native_bridge/native_bridge.cc runtime/arm64/translator_x86_64.cc 2>/dev/null || true
        exit 0
    fi
fi

echo "[QivPlayer Digitalis] Fetching pinned Digitalis (${DIGITALIS_COMMIT}) into ${BT_DIR}..."
BACKUP_DIR="${AOSP_ROOT}/binary_translation_aosp_orig"
if [[ -d "${BT_DIR}" ]] && [[ ! -d "${BACKUP_DIR}" ]]; then
    mv "${BT_DIR}" "${BACKUP_DIR}"
else
    rm -rf "${BT_DIR}"
fi

git clone --depth 1 --branch "${DIGITALIS_BRANCH}" "${DIGITALIS_REPO}" "${BT_DIR}"
CUR_SHA="$(git -C "${BT_DIR}" rev-parse HEAD)"
if [[ "${CUR_SHA}" != "${DIGITALIS_COMMIT}" ]]; then
    git -C "${BT_DIR}" fetch --depth 1 origin "${DIGITALIS_COMMIT}"
    git -C "${BT_DIR}" checkout --detach "${DIGITALIS_COMMIT}"
fi

FINAL_SHA="$(git -C "${BT_DIR}" rev-parse HEAD)"
if [[ "${FINAL_SHA}" != "${DIGITALIS_COMMIT}" ]]; then
    echo "[QivPlayer Digitalis] ERROR: Expected ${DIGITALIS_COMMIT}, got ${FINAL_SHA}." >&2
    exit 1
fi

echo "[QivPlayer Digitalis] Synced pinned Digitalis ARM64 native bridge (${FINAL_SHA}) cleanly."
