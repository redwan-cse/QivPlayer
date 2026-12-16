#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Builds Vulkan wire fuzzers with LLVM source-based coverage, replays the checked-in
# seeds/regressions plus any optional cached corpus directory, and prints ONLY line
# coverage percentages for the three Vulkan decoder/replay/resource-table files.
# Safe to append to GITHUB_STEP_SUMMARY on a public repository (decision D14).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${REPO_ROOT}"

EXTRA_CORPUS_DIR="${1:-}"

# Select matching Clang, llvm-profdata, and llvm-cov versions so profraw format matches.
CXX_BIN="${CXX:-}"
LLVM_PROFDATA_BIN="${LLVM_PROFDATA:-}"
LLVM_COV_BIN="${LLVM_COV:-}"
if [[ -z "${CXX_BIN}" ]]; then
    if command -v clang++-21 >/dev/null 2>&1 && command -v llvm-profdata-21 >/dev/null 2>&1 && command -v llvm-cov-21 >/dev/null 2>&1; then
        CXX_BIN="clang++-21"
        LLVM_PROFDATA_BIN="${LLVM_PROFDATA_BIN:-llvm-profdata-21}"
        LLVM_COV_BIN="${LLVM_COV_BIN:-llvm-cov-21}"
    elif command -v clang++ >/dev/null 2>&1 && command -v llvm-profdata >/dev/null 2>&1 && command -v llvm-cov >/dev/null 2>&1; then
        CXX_BIN="clang++"
        LLVM_PROFDATA_BIN="${LLVM_PROFDATA_BIN:-llvm-profdata}"
        LLVM_COV_BIN="${LLVM_COV_BIN:-llvm-cov}"
    else
        echo "ERROR: clang++ + llvm-profdata + llvm-cov not found." >&2
        exit 1
    fi
else
    LLVM_PROFDATA_BIN="${LLVM_PROFDATA_BIN:-llvm-profdata}"
    LLVM_COV_BIN="${LLVM_COV_BIN:-llvm-cov}"
fi

if [[ ! -f /usr/include/spirv-tools/libspirv.h ]]; then
    echo "ERROR: /usr/include/spirv-tools/libspirv.h not found." >&2
    exit 1
fi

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
    echo "ERROR: Mesa Lavapipe ICD JSON not found under /usr/share/vulkan/icd.d/." >&2
    exit 1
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

COV_TMP="$(mktemp -d)"
trap 'rm -rf "${COV_TMP}"' EXIT

COV_FLAGS=(
    -std=c++23 -O1 -g
    -fprofile-instr-generate -fcoverage-mapping
    -fsanitize=fuzzer -fno-omit-frame-pointer
    -Wall -Wextra -Werror
)

"${CXX_BIN}" "${COV_FLAGS[@]}" "${VK_HOST_INC[@]}" \
    guest/tests/fuzz_vulkan_wire.cpp "${VK_HOST_SRCS[@]}" \
    -o "${COV_TMP}/fuzz_vulkan_wire_cov" -lSPIRV-Tools -pthread

"${CXX_BIN}" "${COV_FLAGS[@]}" "${VK_HOST_INC[@]}" \
    guest/tests/fuzz_vulkan_wire_oracle.cpp "${VK_HOST_SRCS[@]}" \
    -o "${COV_TMP}/fuzz_vulkan_wire_oracle_cov" -lSPIRV-Tools -ldl -pthread

CORPUS_FAST="${COV_TMP}/corpus_fast"
CORPUS_ORACLE="${COV_TMP}/corpus_oracle"
mkdir -p "${CORPUS_FAST}" "${CORPUS_ORACLE}"

# Always include baseline fast seeds so coverage runs cleanly even without a cached corpus.
python3 - "${CORPUS_FAST}" <<'PY'
import pathlib, struct, sys

out_dir = pathlib.Path(sys.argv[1])
hs_body = struct.pack("<IIQ", 4, 0, 0x4794DDA3AD649715)
hs_pkt = struct.pack("<IIQ", 1000001, 16 + len(hs_body), 1) + hs_body
(out_dir / "seed_raw_handshake.bin").write_bytes(b"\x00" + struct.pack("<H", len(hs_pkt)) + hs_pkt)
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

copy_corpus_files() {
    local src="$1"
    local dst="$2"
    if [[ -d "${src}" ]]; then
        find "${src}" -maxdepth 1 -type f ! -name '.gitkeep' -exec cp {} "${dst}/" \;
    fi
}

copy_corpus_files "guest/tests/fuzz_corpus/vk_wire/seeds" "${CORPUS_ORACLE}"
copy_corpus_files "guest/tests/fuzz_corpus/vk_wire/regressions" "${CORPUS_ORACLE}"
copy_corpus_files "guest/tests/fuzz_corpus/vk_wire/seeds" "${CORPUS_FAST}"
copy_corpus_files "guest/tests/fuzz_corpus/vk_wire/regressions" "${CORPUS_FAST}"

if [[ -n "${EXTRA_CORPUS_DIR}" ]] && [[ -d "${EXTRA_CORPUS_DIR}" ]]; then
    if [[ -d "${EXTRA_CORPUS_DIR}/fast" ]] || [[ -d "${EXTRA_CORPUS_DIR}/oracle" ]]; then
        copy_corpus_files "${EXTRA_CORPUS_DIR}/fast" "${CORPUS_FAST}"
        copy_corpus_files "${EXTRA_CORPUS_DIR}/oracle" "${CORPUS_ORACLE}"
    else
        copy_corpus_files "${EXTRA_CORPUS_DIR}" "${CORPUS_FAST}"
        copy_corpus_files "${EXTRA_CORPUS_DIR}" "${CORPUS_ORACLE}"
    fi
fi

# Replay quietly (redirect logs inside temp dir so nothing leaks to public job summaries).
LLVM_PROFILE_FILE="${COV_TMP}/fast_%p.profraw" \
    "${COV_TMP}/fuzz_vulkan_wire_cov" "${CORPUS_FAST}" \
    -artifact_prefix="${COV_TMP}/" -runs=0 -verbosity=0 >"${COV_TMP}/fast_cov.log" 2>&1 || true

LLVM_PROFILE_FILE="${COV_TMP}/oracle_%p.profraw" \
VK_ICD_FILENAMES="${LVP_ICD}" \
VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation" \
QIV_VK_WAIVED_VUIDS_FILE="guest/tests/fuzz_corpus/vk_wire/WAIVED_VUIDS.txt" \
    "${COV_TMP}/fuzz_vulkan_wire_oracle_cov" "${CORPUS_ORACLE}" \
    -artifact_prefix="${COV_TMP}/" -runs=0 -verbosity=0 >"${COV_TMP}/oracle_cov.log" 2>&1 || true

shopt -s nullglob
PROFRAWS=("${COV_TMP}"/*.profraw)
if [[ "${#PROFRAWS[@]}" -eq 0 ]]; then
    echo "ERROR: no .profraw files produced during coverage replay." >&2
    exit 1
fi

"${LLVM_PROFDATA_BIN}" merge -sparse "${PROFRAWS[@]}" -o "${COV_TMP}/merged.profdata"

"${LLVM_COV_BIN}" export --summary-only \
    -instr-profile="${COV_TMP}/merged.profdata" \
    "${COV_TMP}/fuzz_vulkan_wire_cov" \
    -object "${COV_TMP}/fuzz_vulkan_wire_oracle_cov" \
    > "${COV_TMP}/summary.json"

python3 - "${COV_TMP}/summary.json" <<'PY'
import json
import pathlib
import sys

data = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
targets = [
    "host/gfx/vulkan_wire_decoder.cpp",
    "host/gfx/vulkan_cmd_replay.cpp",
    "host/gfx/vulkan_resource_table.cpp",
]
by_suffix = {}
for entry in data.get("data", []):
    for fobj in entry.get("files", []):
        fname = fobj.get("filename", "").replace("\\", "/")
        pct = fobj.get("summary", {}).get("lines", {}).get("percent")
        for t in targets:
            if fname.endswith(t):
                by_suffix[t] = pct

missing = [t for t in targets if t not in by_suffix or by_suffix[t] is None]
if missing:
    print(f"ERROR: missing coverage entries for: {', '.join(missing)}", file=sys.stderr)
    sys.exit(1)

print("### Vulkan Wire Fuzz Line Coverage")
print()
print("| File | Line coverage |")
print("| --- | ---: |")
for t in targets:
    print(f"| `{t}` | {by_suffix[t]:.2f}% |")
PY
