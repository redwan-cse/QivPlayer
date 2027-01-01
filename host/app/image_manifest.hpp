// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Host preflight reader & ABI verifier for staged Android IMAGE_MANIFEST.json (Phase 7A.5 S5.4).
//
// Traceability only, not a security boundary: whoever can replace an Android image on disk can
// replace IMAGE_MANIFEST.json. Runtime enforcement lives in the kernel/host ABI handshakes
// (qiv_asg v2, Vulkan wire v4, gralloc capability tokens).
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::app {

inline constexpr std::string_view kImageManifestFileName = "IMAGE_MANIFEST.json";
inline constexpr uint32_t kImageManifestSchemaVersion = 1u;

struct ImageAbi {
    uint32_t asg = 0u;
    uint32_t vk_wire = 0u;
    uint64_t vk_opcode_hash = 0ULL;
    uint32_t gralloc_handle_ints = 0u;
    std::string render_control_sha256;
};

struct ImageManifest {
    uint32_t schema = 0u;
    std::string repo_commit;
    bool repo_dirty = false;
    std::string flavour;
    std::string lunch_target;
    std::string kernel_flavour;
    std::string signing_kind;
    std::vector<std::string> signing_cert_sha256;
    ImageAbi abi{};
};

// Returns the compile-time ABI versions this host binary was built with.
[[nodiscard]] ImageAbi host_image_abi();

// Returns an empty string when the image ABI matches the host build.
// Otherwise returns a user-facing diagnostic naming the mismatched interface,
// both values, and the commit the image was built from.
[[nodiscard]] std::string abi_mismatch(
    const ImageAbi& image,
    const ImageAbi& host,
    std::string_view image_commit);

// Parses IMAGE_MANIFEST.json content without performing filesystem I/O.
[[nodiscard]] std::expected<ImageManifest, std::string> parse_image_manifest(
    std::string_view json);

// Reads and parses <android_dir>/IMAGE_MANIFEST.json.
[[nodiscard]] std::expected<ImageManifest, std::string> load_image_manifest(
    const std::filesystem::path& android_dir);

// Host preflight: loads <android_dir>/IMAGE_MANIFEST.json and verifies all ABI fields
// against host_image_abi(). Missing/malformed manifest or any mismatch returns an error.
[[nodiscard]] std::expected<ImageManifest, std::string> verify_stage_image_manifest(
    const std::filesystem::path& android_dir);

// Verifies that a parsed manifest represents a clean, owner-signed shipping `user` image
// paired with a `shipping` kernel (rejecting dev, dirty, aosp-test-keys, and throwaway-dryrun).
[[nodiscard]] std::expected<void, std::string> validate_owner_signed_shipping_manifest(
    const ImageManifest& manifest);

// Reads the image flavour ("dev" or "shipping") from <android_dir>/IMAGE_MANIFEST.json,
// returning std::nullopt when the manifest is absent or unreadable.
[[nodiscard]] std::optional<std::string> read_stage_image_flavour(
    const std::filesystem::path& android_dir);

// Formats a minimal schema-1 IMAGE_MANIFEST.json matching host_image_abi() (for unit tests).
[[nodiscard]] std::string format_matching_image_manifest_json(
    std::string_view repo_commit = "0000000000000000000000000000000000000000",
    std::string_view flavour = "dev");

} // namespace qiv::app
