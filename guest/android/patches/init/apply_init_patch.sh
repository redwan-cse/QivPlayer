#!/usr/bin/env bash
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
# Idempotently patches AOSP system/core/init/{property_service,first_stage_init,builtins}.cpp so:
# 1. ro.boot.qiv_low_ram (0/1) dynamically sets ro.config.low_ram before read-only commit.
# 2. ro.build.tags & ro.*.build.tags report release-keys and :userdebug/test-keys fingerprint
#    suffixes are normalized to :user/release-keys while preserving genuine Option A prefix.
# 3. ro.boot.qiv_{brand,device,manufacturer,model} cleanly populate ro.product.* at boot
#    (decoding '~' -> ' ') before partition fallback runs.
# 4. ro.boot.qiv_gpu_{vendor,renderer} are mirrored into app-readable ro.vendor.qiv_gpu_*.
# 5. first_stage_init preserves /qiv_host_adb_key across SwitchRoot into /second_stage_resources/,
#    second-stage init stages it in PID 1 memory before umount(kSecondStageRes), and post-fs-data
#    built-in `qiv_sync_adb_key` merges it into /data/misc/adb/adb_keys (0640).
set -euo pipefail

AOSP_SRC="${1:-}"
if [[ -z "${AOSP_SRC}" ]]; then
    echo "Usage: $0 <aosp-src-root>" >&2
    exit 2
fi

CORE_DIR="${AOSP_SRC}/system/core"
PROP_CPP="${CORE_DIR}/init/property_service.cpp"
FIRST_CPP="${CORE_DIR}/init/first_stage_init.cpp"
INIT_CPP="${CORE_DIR}/init/init.cpp"
BUILTINS_CPP="${CORE_DIR}/init/builtins.cpp"

for f in "${PROP_CPP}" "${FIRST_CPP}" "${INIT_CPP}" "${BUILTINS_CPP}"; do
    if [[ ! -f "${f}" ]]; then
        echo "[QivPlayer init patch] ERROR: ${f} not found." >&2
        exit 1
    fi
done

PATCH_TAG="QIV_BOOT_PRODUCT_PROPS_PATCH_V5"
if grep -q "${PATCH_TAG}" "${PROP_CPP}" && \
   grep -q "${PATCH_TAG}" "${FIRST_CPP}" && \
   grep -q "${PATCH_TAG}" "${INIT_CPP}" && \
   grep -q "${PATCH_TAG}" "${BUILTINS_CPP}" && \
   grep -q "O_DIRECTORY | O_NOFOLLOW" "${BUILTINS_CPP}"; then
    echo "[QivPlayer init patch] Already applied (${PATCH_TAG}) to system/core/init."
    exit 0
fi

# Restore clean upstream copies whenever upgrading from an older patch tag or partial state.
for rel in init/property_service.cpp init/first_stage_init.cpp init/init.cpp init/builtins.cpp; do
    if grep -q "QIV_BOOT_PRODUCT_PROPS_PATCH" "${CORE_DIR}/${rel}"; then
        git -C "${CORE_DIR}" checkout -- "${rel}"
    fi
done

python3 - "${PROP_CPP}" "${FIRST_CPP}" "${INIT_CPP}" "${BUILTINS_CPP}" "${PATCH_TAG}" <<'PYEOF'
import pathlib, sys

prop_p = pathlib.Path(sys.argv[1])
first_p = pathlib.Path(sys.argv[2])
init_p = pathlib.Path(sys.argv[3])
builtins_p = pathlib.Path(sys.argv[4])
tag = sys.argv[5]

# --- 1. system/core/init/property_service.cpp ---
txt = prop_p.read_text(encoding="utf-8")

anchor_low_ram = "    initialize_microdroid_properties(&properties);"
if anchor_low_ram not in txt:
    raise SystemExit(f"Could not find anchor '{anchor_low_ram}' in {prop_p}")

low_ram_snippet = anchor_low_ram + f"""
    // {tag}: apply dynamic ro.config.low_ram + release-keys build tags & fingerprint suffix.
    {{
        const std::string qiv_low_ram = GetProperty("ro.boot.qiv_low_ram", "");
        if (qiv_low_ram == "0") {{
            properties["ro.config.low_ram"] = "false";
        }} else if (qiv_low_ram == "1") {{
            properties["ro.config.low_ram"] = "true";
        }}
        for (const char* tag_prop : {{
                 "ro.build.tags",
                 "ro.system.build.tags",
                 "ro.vendor.build.tags",
                 "ro.product.build.tags",
                 "ro.system_ext.build.tags",
                 "ro.vendor_dlkm.build.tags"}}) {{
            properties[tag_prop] = "release-keys";
        }}
        for (const char* type_prop : {{
                 "ro.build.type",
                 "ro.system.build.type",
                 "ro.vendor.build.type",
                 "ro.product.build.type",
                 "ro.system_ext.build.type",
                 "ro.vendor_dlkm.build.type"}}) {{
            properties[type_prop] = "user";
        }}
        auto replace_all_substr = [](std::string& s, const std::string& from, const std::string& to) {{
            size_t pos = 0u;
            while ((pos = s.find(from, pos)) != std::string::npos) {{
                s.replace(pos, from.size(), to);
                pos += to.size();
            }}
        }};
        for (const char* meta_prop : {{
                 "ro.build.flavor",
                 "ro.build.description",
                 "ro.build.display.id"}}) {{
            auto it = properties.find(meta_prop);
            if (it != properties.end()) {{
                replace_all_substr(it->second, "userdebug", "user");
                replace_all_substr(it->second, "test-keys", "release-keys");
            }}
        }}
        const std::string kDebugSuffix = ":userdebug/test-keys";
        const std::string kReleaseSuffix = ":user/release-keys";
        for (auto& [prop_name, prop_val] : properties) {{
            if (prop_name == "ro.build.fingerprint" ||
                (prop_name.size() > 18u &&
                 prop_name.compare(prop_name.size() - 18u, 18u, ".build.fingerprint") == 0)) {{
                if (prop_val.size() >= kDebugSuffix.size() &&
                    prop_val.compare(prop_val.size() - kDebugSuffix.size(),
                                     kDebugSuffix.size(), kDebugSuffix) == 0) {{
                    prop_val.replace(prop_val.size() - kDebugSuffix.size(),
                                     kDebugSuffix.size(), kReleaseSuffix);
                }}
            }}
        }}
    }}"""
txt = txt.replace(anchor_low_ram, low_ram_snippet, 1)

anchor_loop = "    for (const auto& ro_product_prop : RO_PRODUCT_PROPS) {"
if anchor_loop not in txt:
    raise SystemExit(f"Could not find anchor '{anchor_loop}' in {prop_p}")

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
    raise SystemExit(f"Could not find anchor 'base_prop_val' in {prop_p}")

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
prop_p.write_text(txt, encoding="utf-8")

# --- 2. system/core/init/first_stage_init.cpp ---
ftxt = first_p.read_text(encoding="utf-8")
anchor_first = '    LOG(INFO) << "init first stage started!";'
if anchor_first not in ftxt:
    raise SystemExit(f"Could not find anchor '{anchor_first}' in {first_p}")

first_snippet = anchor_first + f"""
    // {tag}: preserve validated host local adbkey.pub across SwitchRoot via /second_stage_resources.
    {{
        struct stat key_st {{}};
        if (lstat("/qiv_host_adb_key", &key_st) == 0 && S_ISREG(key_st.st_mode) &&
            key_st.st_size > 0 && key_st.st_size <= 2048) {{
            std::string host_key;
            if (android::base::ReadFileToString("/qiv_host_adb_key", &host_key)) {{
                const std::string dst = std::string(kSecondStageRes) + "/qiv_host_adb_key";
                if (android::base::WriteStringToFile(host_key, dst, 0600, 0, 0)) {{
                    LOG(INFO) << "Preserved host ADB pubkey in " << dst;
                }}
            }}
            unlink("/qiv_host_adb_key");
        }}
    }}"""
ftxt = ftxt.replace(anchor_first, first_snippet, 1)
first_p.write_text(ftxt, encoding="utf-8")

# --- 3. system/core/init/init.cpp ---
itxt = init_p.read_text(encoding="utf-8")
anchor_inc = "#include <sys/mount.h>"
if anchor_inc not in itxt:
    raise SystemExit(f"Could not find anchor '{anchor_inc}' in {init_p}")
if "#include <sys/stat.h>" not in itxt:
    itxt = itxt.replace(anchor_inc, anchor_inc + "\n#include <sys/stat.h>", 1)

anchor_umount = """static void UmountSecondStageRes() {
    if (umount(kSecondStageRes) != 0) {"""
if anchor_umount not in itxt:
    raise SystemExit(f"Could not find anchor 'UmountSecondStageRes' in {init_p}")

umount_snippet = f"""void StageQivHostAdbKey(std::string key);

static void UmountSecondStageRes() {{
    // {tag}: capture validated host local adbkey.pub in PID 1 memory before unmounting kSecondStageRes.
    {{
        const std::string src = std::string(kSecondStageRes) + "/qiv_host_adb_key";
        struct stat st {{}};
        if (lstat(src.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size > 0 && st.st_size <= 2048) {{
            std::string host_key;
            if (android::base::ReadFileToString(src, &host_key)) {{
                StageQivHostAdbKey(std::move(host_key));
                LOG(INFO) << "Staged host ADB pubkey in init memory before umount";
            }}
        }}
    }}
    if (umount(kSecondStageRes) != 0) {{"""
itxt = itxt.replace(anchor_umount, umount_snippet, 1)
init_p.write_text(itxt, encoding="utf-8")

# --- 4. system/core/init/builtins.cpp ---
btxt = builtins_p.read_text(encoding="utf-8")
anchor_b_fn = "static Result<void> do_copy(const BuiltinArguments& args) {"
if anchor_b_fn not in btxt:
    raise SystemExit(f"Could not find anchor '{anchor_b_fn}' in {builtins_p}")

sync_fn_snippet = f"""// {tag}: merge local host adbkey.pub into /data/misc/adb/adb_keys on post-fs-data.
static std::string g_qiv_host_adb_key;

void StageQivHostAdbKey(std::string key) {{
    g_qiv_host_adb_key = std::move(key);
}}

static Result<void> do_qiv_sync_adb_key(const BuiltinArguments&) {{
    constexpr const char* kDir = "/data/misc/adb";
    constexpr const char* kFileName = "adb_keys";
    constexpr const char* kDst = "/data/misc/adb/adb_keys";
    constexpr off_t kMaxExistingBytes = 65536;
    std::string key = std::move(g_qiv_host_adb_key);
    g_qiv_host_adb_key.clear();
    if (key.empty()) {{
        return {{}};
    }}
    while (!key.empty() && (key.back() == '\\r' || key.back() == '\\n')) {{
        key.pop_back();
    }}
    if (key.size() < 128u || key.size() > 1601u ||
        key.find('\\n') != std::string::npos || key.find('\\r') != std::string::npos) {{
        return {{}};
    }}
    const std::string key_token = key.substr(0u, key.find(' '));
    if (mkdir(kDir, 02750) == 0) {{
        lchown(kDir, 1000, 2000);
        selinux_android_restorecon(kDir, 0);
    }}
    android::base::unique_fd dir_fd(open(kDir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!dir_fd.ok()) {{
        PLOG(ERROR) << "qiv_sync_adb_key: refusing unsafe/non-directory " << kDir;
        return {{}};
    }}
    std::string existing;
    struct stat dst_st {{}};
    if (fstatat(dir_fd.get(), kFileName, &dst_st, AT_SYMLINK_NOFOLLOW) == 0) {{
        if (!S_ISREG(dst_st.st_mode) || dst_st.st_size < 0 || dst_st.st_size > kMaxExistingBytes) {{
            LOG(ERROR) << "qiv_sync_adb_key: refusing non-regular or oversized " << kDst;
            return {{}};
        }}
        android::base::unique_fd rfd(openat(dir_fd.get(), kFileName, O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        if (!rfd.ok() || !android::base::ReadFdToString(rfd.get(), &existing)) {{
            PLOG(ERROR) << "qiv_sync_adb_key: failed reading " << kDst;
            return {{}};
        }}
    }} else if (errno != ENOENT) {{
        PLOG(ERROR) << "qiv_sync_adb_key: fstatat failed on " << kDst;
        return {{}};
    }}
    bool already_present = false;
    size_t pos = 0u;
    while (pos < existing.size()) {{
        size_t nl = existing.find('\\n', pos);
        if (nl == std::string::npos) {{
            nl = existing.size();
        }}
        std::string line = existing.substr(pos, nl - pos);
        while (!line.empty() && line.back() == '\\r') {{
            line.pop_back();
        }}
        const std::string line_token = line.substr(0u, line.find(' '));
        if (!line_token.empty() && line_token == key_token) {{
            already_present = true;
            break;
        }}
        pos = (nl < existing.size()) ? (nl + 1u) : existing.size();
    }}
    if (!already_present) {{
        if (!existing.empty() && existing.back() != '\\n') {{
            existing.push_back('\\n');
        }}
        existing.append(key);
        existing.push_back('\\n');
        android::base::unique_fd wfd(
            openat(dir_fd.get(), kFileName, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0640));
        if (!wfd.ok() || !android::base::WriteStringToFd(existing, wfd.get())) {{
            PLOG(ERROR) << "qiv_sync_adb_key: failed writing " << kDst;
            return {{}};
        }}
        (void)fchown(wfd.get(), 1000, 2000);
        (void)fchmod(wfd.get(), 0640);
    }} else {{
        (void)fchownat(dir_fd.get(), kFileName, 1000, 2000, AT_SYMLINK_NOFOLLOW);
        (void)fchmodat(dir_fd.get(), kFileName, 0640, AT_SYMLINK_NOFOLLOW);
    }}
    selinux_android_restorecon(kDst, 0);
    LOG(INFO) << "qiv_sync_adb_key: synchronized local host ADB public key";
    return {{}};
}}

""" + anchor_b_fn
btxt = btxt.replace(anchor_b_fn, sync_fn_snippet, 1)

anchor_b_map = '        {"copy",                    {2,     2,    {true,   do_copy}}},'
if anchor_b_map not in btxt:
    raise SystemExit(f"Could not find anchor '{anchor_b_map}' in {builtins_p}")

btxt = btxt.replace(
    anchor_b_map,
    anchor_b_map + '\n        {"qiv_sync_adb_key",        {0,     0,    {false,  do_qiv_sync_adb_key}}},',
    1,
)
builtins_p.write_text(btxt, encoding="utf-8")
PYEOF

echo "[QivPlayer init patch] Applied ${PATCH_TAG} cleanly to property_service, first_stage_init, init, and builtins."
