// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qiv::vmm {

// Strictly validates a single-line Android ADB RSA public key from local adbkey.pub.
// Strips trailing CR/LF and rejects empty, out-of-range, multi-line, shell-metacharacter,
// or non-ASCII inputs.
[[nodiscard]] std::optional<std::string> validate_adb_pubkey_line(std::string_view raw);

// Builds a 4-byte-aligned uncompressed SVR4 "newc" (070701) CPIO archive containing a
// single regular file and TRAILER!!! record, suitable for in-memory initramfs concatenation.
[[nodiscard]] std::optional<std::vector<std::byte>> build_single_file_newc_cpio(
    std::string_view filename,
    std::string_view content,
    uint32_t mode = 0100600u);

// Concatenates an optional uncompressed CPIO overlay onto a base initramfs image in memory,
// padding the base image with NUL bytes to a 4-byte boundary per Linux init/initramfs.c.
[[nodiscard]] std::vector<std::byte> concat_initramfs_cpio(
    std::span<const std::byte> base,
    std::span<const std::byte> overlay);

// Reads, strictly validates (regular non-reparse file, single key line, <= 2048 bytes),
// and wraps a specific adbkey.pub file into a newc CPIO overlay storing `/qiv_host_adb_key`
// (mode 0600). Returns an error string when missing, unsafe, or invalid.
[[nodiscard]] std::expected<std::vector<std::byte>, std::string>
load_adb_key_initramfs_overlay_from_file_checked(
    const std::filesystem::path& pubkey_path);

// Reads, strictly validates, and wraps a specific adbkey.pub file into a newc CPIO overlay
// storing `/qiv_host_adb_key` (mode 0600). Returns an empty vector if missing or invalid.
[[nodiscard]] std::vector<std::byte> load_adb_key_initramfs_overlay_from_file(
    const std::filesystem::path& pubkey_path);

// Loads the current Windows user's local ADB public key (%ANDROID_USER_HOME%\adbkey.pub or
// %USERPROFILE%\.android\adbkey.pub) into an in-memory newc CPIO overlay for guest boot.
// Returns an empty vector if no valid local adbkey.pub exists.
[[nodiscard]] std::vector<std::byte> load_local_adb_key_initramfs_overlay();

} // namespace qiv::vmm
