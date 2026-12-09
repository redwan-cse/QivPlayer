#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently restores Android 16 compatibility invariants broken on AOSP trunk_staging:
#   1. CombinedDeliMessageQueue/MessageQueue.java: restore @UnsupportedAppUsage on Message next()
#      (present in LegacyMessageQueue.java) so native x86_64 Firefox GeckoLoader.nativeRun and
#      API 37+ apps calling android.os.MessageQueue.next() via JNI do not hit hiddenapi denial.
#   2. gpuservice GpuWork.cpp: check access(mapPath, F_OK) before constructing bpf::BpfMap(mapPath)
#      because Connectivity's BpfMap constructor calls abort() on ENOENT when gpu_work_period
#      tracepoint maps are absent, preventing gpuservice from SIGABRT-crashing every 31 seconds.
set -euo pipefail

AOSP_SRC="${1:-}"
if [[ -z "${AOSP_SRC}" ]]; then
    echo "Usage: $0 <aosp-src-root>" >&2
    exit 2
fi

MQ_FILE="${AOSP_SRC}/frameworks/base/core/java/android/os/CombinedDeliMessageQueue/MessageQueue.java"
GPUWORK_FILE="${AOSP_SRC}/frameworks/native/services/gpuservice/gpuwork/GpuWork.cpp"

if [[ ! -f "${MQ_FILE}" ]]; then
    echo "[QivPlayer framework compat patch] ERROR: ${MQ_FILE} not found." >&2
    exit 1
fi
if [[ ! -f "${GPUWORK_FILE}" ]]; then
    echo "[QivPlayer framework compat patch] ERROR: ${GPUWORK_FILE} not found." >&2
    exit 1
fi

python3 - "${MQ_FILE}" "${GPUWORK_FILE}" <<'PYEOF'
import pathlib, sys

mq_path = pathlib.Path(sys.argv[1])
gw_path = pathlib.Path(sys.argv[2])

mq = mq_path.read_text(encoding="utf-8")
if "QIV_FRAMEWORK_COMPAT_PATCH_V1" not in mq:
    anchor = "    Message next() {\n        if (sUseDeliQueue) {"
    if anchor not in mq:
        raise SystemExit(f"Missing anchor in {mq_path}")
    replacement = (
        "    // QIV_FRAMEWORK_COMPAT_PATCH_V1\n"
        "    @UnsupportedAppUsage\n"
        "    Message next() {\n"
        "        if (sUseDeliQueue) {"
    )
    mq = mq.replace(anchor, replacement, 1)
    mq_path.write_text(mq, encoding="utf-8")
    print(f"[QivPlayer framework compat patch] Patched {mq_path}")
else:
    print(f"[QivPlayer framework compat patch] {mq_path} already patched.")

gw = gw_path.read_text(encoding="utf-8")
if "QIV_FRAMEWORK_COMPAT_PATCH_V1" not in gw:
    anchor = (
        "bool getBpfMap(const char* mapPath, bpf::BpfMap<Key, Value>* out) {\n"
        "    errno = 0;\n"
        "    auto map = bpf::BpfMap<Key, Value>(mapPath);"
    )
    if anchor not in gw:
        raise SystemExit(f"Missing anchor in {gw_path}")
    replacement = (
        "bool getBpfMap(const char* mapPath, bpf::BpfMap<Key, Value>* out) {\n"
        "    // QIV_FRAMEWORK_COMPAT_PATCH_V1: avoid BpfMap constructor Abort() when map is absent.\n"
        "    errno = 0;\n"
        "    if (access(mapPath, F_OK) != 0) {\n"
        "        ALOGW(\"BPF map %s unavailable [%d(%s)]\", mapPath, errno, strerror(errno));\n"
        "        return false;\n"
        "    }\n"
        "    auto map = bpf::BpfMap<Key, Value>(mapPath);"
    )
    gw = gw.replace(anchor, replacement, 1)
    gw_path.write_text(gw, encoding="utf-8")
    print(f"[QivPlayer framework compat patch] Patched {gw_path}")
else:
    print(f"[QivPlayer framework compat patch] {gw_path} already patched.")
PYEOF
