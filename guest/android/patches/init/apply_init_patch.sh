#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently patches AOSP system/core/init/property_service.cpp so:
# 1. ro.boot.qiv_low_ram (0/1) dynamically sets ro.config.low_ram before read-only commit.
# 2. ro.build.fingerprint preserves our genuine AOSP 16 system fingerprint (Option A).
# 3. ro.boot.qiv_{brand,device,manufacturer,model} cleanly populate ro.product.* at boot
#    (decoding '~' -> ' ') before partition fallback runs.
# 4. ro.boot.qiv_gpu_{vendor,renderer} are mirrored into app-readable ro.vendor.qiv_gpu_*.
set -euo pipefail

AOSP_SRC="${1:-}"
if [[ -z "${AOSP_SRC}" ]]; then
    echo "Usage: $0 <aosp-src-root>" >&2
    exit 2
fi

CORE_DIR="${AOSP_SRC}/system/core"
PROP_CPP="${CORE_DIR}/init/property_service.cpp"

if [[ ! -f "${PROP_CPP}" ]]; then
    echo "[QivPlayer init patch] ERROR: ${PROP_CPP} not found." >&2
    exit 1
fi

PATCH_TAG="QIV_BOOT_PRODUCT_PROPS_PATCH_V1"
if grep -q "${PATCH_TAG}" "${PROP_CPP}"; then
    echo "[QivPlayer init patch] Already applied (${PATCH_TAG}) to ${PROP_CPP}."
    exit 0
fi

# If an older QivPlayer init patch tag is present, restore clean upstream before re-applying.
if grep -q "QIV_BOOT_PRODUCT_PROPS_PATCH" "${PROP_CPP}"; then
    git -C "${CORE_DIR}" checkout -- init/property_service.cpp
fi

python3 - "${PROP_CPP}" "${PATCH_TAG}" <<'PYEOF'
import pathlib, sys

p = pathlib.Path(sys.argv[1])
tag = sys.argv[2]
txt = p.read_text(encoding="utf-8")

# Anchor 1: dynamic ro.config.low_ram from ro.boot.qiv_low_ram right after microdroid prop hook.
anchor_low_ram = "    initialize_microdroid_properties(&properties);"
if anchor_low_ram not in txt:
    raise SystemExit(f"Could not find anchor '{anchor_low_ram}' in {p}")

low_ram_snippet = anchor_low_ram + f"""
    // {tag}: apply dynamic ro.config.low_ram from ro.boot.qiv_low_ram (0 -> false, 1 -> true).
    {{
        const std::string qiv_low_ram = GetProperty("ro.boot.qiv_low_ram", "");
        if (qiv_low_ram == "0") {{
            properties["ro.config.low_ram"] = "false";
        }} else if (qiv_low_ram == "1") {{
            properties["ro.config.low_ram"] = "true";
        }}
    }}"""
txt = txt.replace(anchor_low_ram, low_ram_snippet, 1)

# Anchor 2: inside property_initialize_ro_product_props(), preserve genuine AOSP fingerprint (Option A),
# mirror ro.boot.qiv_gpu_{vendor,renderer} -> ro.vendor.qiv_gpu_*, and override ro.product.{brand,device,manufacturer,model}.
anchor_loop = "    for (const auto& ro_product_prop : RO_PRODUCT_PROPS) {"
if anchor_loop not in txt:
    raise SystemExit(f"Could not find anchor '{anchor_loop}' in {p}")

prelude_snippet = f"""    // {tag}: preserve genuine AOSP ro.build.fingerprint before Option A ro.product.* overrides.
    if (GetProperty("ro.build.fingerprint", EMPTY).empty()) {{
        const std::string sys_fp = GetProperty("ro.system.build.fingerprint", EMPTY);
        if (!sys_fp.empty()) {{
            std::string fp_err;
            PropertySetNoSocket("ro.build.fingerprint", sys_fp, &fp_err);
        }}
    }}
    auto decode_qiv_boot_tilde = [](std::string val) {{
        for (char& ch : val) {{
            if (ch == '~') {{
                ch = ' ';
            }}
        }}
        return val;
    }};
    for (const char* gpu_key : {{"vendor", "renderer"}}) {{
        const std::string boot_gpu = GetProperty(std::string("ro.boot.qiv_gpu_") + gpu_key, EMPTY);
        if (!boot_gpu.empty()) {{
            std::string gpu_err;
            PropertySetNoSocket(std::string("ro.vendor.qiv_gpu_") + gpu_key,
                                decode_qiv_boot_tilde(boot_gpu), &gpu_err);
        }}
    }}

""" + anchor_loop
txt = txt.replace(anchor_loop, prelude_snippet, 1)

anchor_base_check = """        std::string base_prop_val = GetProperty(base_prop, EMPTY);
        if (!base_prop_val.empty()) {
            continue;
        }"""
if anchor_base_check not in txt:
    raise SystemExit(f"Could not find anchor 'base_prop_val' in {p}")

override_snippet = anchor_base_check + """

        const std::string prop_key(ro_product_prop);
        if (prop_key == "brand" || prop_key == "device" ||
            prop_key == "manufacturer" || prop_key == "model") {
            std::string boot_override = GetProperty("ro.boot.qiv_" + prop_key, EMPTY);
            if (!boot_override.empty()) {
                boot_override = decode_qiv_boot_tilde(std::move(boot_override));
                LOG(INFO) << "Setting product property " << base_prop << " to '" << boot_override
                          << "' (from ro.boot.qiv_" << prop_key << ")";
                std::string error;
                auto res = PropertySetNoSocket(base_prop, boot_override, &error);
                if (res != PROP_SUCCESS) {
                    LOG(ERROR) << "Error setting product property " << base_prop
                               << ": err=" << res << " (" << error << ")";
                }
                continue;
            }
        }"""
txt = txt.replace(anchor_base_check, override_snippet, 1)

p.write_text(txt, encoding="utf-8")
PYEOF

echo "[QivPlayer init patch] Applied Option A boot product/GPU/low_ram patch cleanly to ${PROP_CPP}."
