// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace qiv::app {

// Experimental Google Play integration policy (Phase 7A.5 S3.6 / #11, Owner Q3 decision).
// Public Release builds compile with QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=0 (Disabled).
// Non-Release developer builds allow internal testing only where permitted by applicable licenses.
enum class PlayFlowPolicy : uint8_t {
    Disabled = 0,       // Public production builds: download, import, and overlay mount refused.
    DeveloperOptIn = 1, // Internal developer testing behind explicit user consent.
};

#if defined(QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW) && QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW
inline constexpr bool kExperimentalPlayFlowEnabled = true;
inline constexpr PlayFlowPolicy kPlayFlowPolicy = PlayFlowPolicy::DeveloperOptIn;
#else
inline constexpr bool kExperimentalPlayFlowEnabled = false;
inline constexpr PlayFlowPolicy kPlayFlowPolicy = PlayFlowPolicy::Disabled;
#endif

[[nodiscard]] std::expected<void, std::string> validate_play_flow_policy(
    PlayFlowPolicy policy,
    bool disclaimer_accepted);

inline constexpr const char* kGooglePlayStoreManifestUrl =
    "https://dl.google.com/android/repository/sys-img/google_apis_playstore/sys-img2-3.xml";
inline constexpr const char* kGooglePlayStoreBaseUrl =
    "https://dl.google.com/android/repository/sys-img/google_apis_playstore/";

struct SdkImageDescriptor {
    std::string api_level;
    std::string abi;
    std::string url;
    std::string sha1_hex;
    uint64_t size_bytes = 0ULL;
};

enum class GmsInstallStage : uint8_t {
    Idle = 0,
    ResolvingManifest,
    Downloading,
    VerifyingChecksum,
    ExtractingArchive,
    PackingOverlay,
    Completed,
    Cancelled,
    Failed,
};

struct GmsInstallProgress {
    GmsInstallStage stage = GmsInstallStage::Idle;
    uint64_t bytes_done = 0ULL;
    uint64_t bytes_total = 0ULL;
    std::string status_text;
    std::string error_text;
};

struct GmsInstallRequest {
    bool disclaimer_accepted = false;
    std::filesystem::path kernel_path;
    std::filesystem::path packer_initramfs_path;
    std::filesystem::path output_overlay_path;
    std::filesystem::path local_source_path; // Optional local ZIP or system.img for offline/custom install
    std::string api_level = "36";
    std::string abi = "x86_64";
};

// Pure helpers (unit-tested without network access).
[[nodiscard]] bool is_trusted_google_sdk_url(std::string_view url) noexcept;
[[nodiscard]] std::expected<std::string, std::string> resolve_trusted_redirect_url(
    std::string_view current_url,
    std::string_view location_header);
[[nodiscard]] std::optional<std::filesystem::path> find_extracted_system_image(
    const std::filesystem::path& root);
[[nodiscard]] std::expected<SdkImageDescriptor, std::string> parse_sdk_playstore_manifest(
    std::string_view xml,
    std::string_view api_level = "36",
    std::string_view abi = "x86_64");
[[nodiscard]] std::expected<std::string, std::string> compute_file_sha1_hex(
    const std::filesystem::path& path);
[[nodiscard]] std::expected<void, std::string> verify_file_sha1(
    const std::filesystem::path& path,
    std::string_view expected_sha1_hex);

// Runs a brief headless QivPlayer Linux 6.1 microVM worker to extract allowlisted minimal Play Store
// + GMS Core + GSF + privapp/sysconfig XMLs from source_disk_or_zip into a read-only-mountable
// ext4 overlay image (zero WSL prerequisite on Windows).
[[nodiscard]] std::expected<void, std::string> pack_gms_overlay_via_microvm(
    const std::filesystem::path& kernel_path,
    const std::filesystem::path& packer_initramfs_path,
    const std::filesystem::path& source_image_path,
    const std::filesystem::path& output_overlay_path,
    const std::atomic<bool>& cancel_flag,
    std::string* out_serial_diag = nullptr);

// Background WinHTTP + microVM 1-click Play Store overlay installer.
class GmsOverlayInstaller {
public:
    GmsOverlayInstaller() = default;
    ~GmsOverlayInstaller();

    GmsOverlayInstaller(const GmsOverlayInstaller&) = delete;
    GmsOverlayInstaller& operator=(const GmsOverlayInstaller&) = delete;

    [[nodiscard]] std::expected<void, std::string> start_sdk_install(const GmsInstallRequest& req);
    [[nodiscard]] std::expected<void, std::string> start_local_source_install(const GmsInstallRequest& req);

    void cancel() noexcept;
    void wait();

    [[nodiscard]] bool is_running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }
    [[nodiscard]] GmsInstallProgress progress() const;

private:
    void set_progress(
        GmsInstallStage stage,
        uint64_t done,
        uint64_t total,
        std::string status,
        std::string err = {});
    void run_sdk_worker(const GmsInstallRequest& req) noexcept;
    void run_local_worker(const GmsInstallRequest& req) noexcept;

    mutable std::mutex mu_;
    GmsInstallProgress progress_{};
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_flag_{false};
    std::mutex active_http_mu_;
    void* active_http_req_ = nullptr; // HINTERNET owned by worker or closed once by cancel()
    std::thread worker_;
};

} // namespace qiv::app
