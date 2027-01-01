// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "app/root_workspace.hpp"
#include "app/private_adb_supervisor.hpp"

#include <Windows.h>
#include <bcrypt.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstring>
#include <limits>
#include <vector>

namespace qiv::app {

namespace {

constexpr std::string_view kStateFile = "state.json";
constexpr std::string_view kOperationFile = "operation.json";
constexpr std::string_view kGenerationsDir = "generations";
constexpr std::string_view kPendingDir = "pending";
constexpr std::string_view kBootManifestFile = "boot.json";
constexpr std::string_view kRamdiskFile = "android-ramdisk.cpio.gz";
constexpr std::string_view kUserdataFile = "userdata.ext4.img";
constexpr std::string_view kCorruptJournalPayload = "{corrupt-journal-entry";

struct UniqueHandle {
    HANDLE value = INVALID_HANDLE_VALUE;

    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) noexcept : value(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : value(other.value) {
        other.value = INVALID_HANDLE_VALUE;
    }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            value = other.value;
            other.value = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return value != nullptr && value != INVALID_HANDLE_VALUE;
    }

    void reset() noexcept {
        if (valid()) {
            CloseHandle(value);
            value = INVALID_HANDLE_VALUE;
        }
    }
};

RootWorkspaceError make_err(RootErrorCode code, std::string msg) {
    return RootWorkspaceError{code, std::move(msg)};
}

std::filesystem::path ws_dir_for(
    const std::filesystem::path& developer_root,
    std::string_view instance_uuid) {
    return developer_root / std::string(instance_uuid);
}

std::expected<void, RootWorkspaceError> check_no_reparse_if_exists(
    const std::filesystem::path& path,
    bool expect_dir,
    bool expect_file) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return {};
        }
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "developer workspace path attributes could not be verified"));
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "reparse point rejected under developer workspace"));
    }
    const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    if (expect_dir && !is_dir) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "expected directory under developer workspace"));
    }
    if (expect_file && is_dir) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "expected regular file under developer workspace"));
    }
    return {};
}

std::expected<void, RootWorkspaceError> check_existing_regular_non_reparse(
    const std::filesystem::path& path,
    RootErrorCode missing_code,
    std::string_view label) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected(make_err(missing_code, "missing " + std::string(label)));
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "non-regular or reparse " + std::string(label)));
    }
    return {};
}

std::expected<void, RootWorkspaceError> check_developer_chain_no_reparse(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& target_path) {
    if (auto r = check_no_reparse_if_exists(developer_root, true, false); !r.has_value()) {
        return r;
    }
    std::error_code ec;
    const auto rel = target_path.lexically_relative(developer_root);
    if (rel.empty() || rel.native().starts_with(L"..")) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "developer workspace path escaped developer root"));
    }
    std::filesystem::path cur = developer_root;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") {
            continue;
        }
        cur /= part;
        if (auto r = check_no_reparse_if_exists(cur, false, false); !r.has_value()) {
            return r;
        }
    }
    return {};
}

std::expected<void, RootWorkspaceError> check_tree_no_reparse(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& dir_path) {
    if (auto r = check_developer_chain_no_reparse(developer_root, dir_path); !r.has_value()) {
        return r;
    }
    const DWORD root_attrs = GetFileAttributesW(dir_path.c_str());
    if (root_attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return {};
        }
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed inspecting developer workspace directory"));
    }
    if ((root_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "developer workspace entry is not a directory"));
    }
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        dir_path, std::filesystem::directory_options::none, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end) {
        if (auto r = check_no_reparse_if_exists(it->path(), false, false); !r.has_value()) {
            return r;
        }
        it.increment(ec);
    }
    if (ec) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed traversing developer workspace tree"));
    }
    return {};
}

std::expected<void, RootWorkspaceError> ensure_dir_no_reparse(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& dir_path) {
    if (auto r = check_developer_chain_no_reparse(developer_root, dir_path); !r.has_value()) {
        return r;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir_path, ec);
    if (ec) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed creating developer workspace directory"));
    }
    return check_no_reparse_if_exists(dir_path, true, false);
}

std::expected<std::optional<std::string>, RootWorkspaceError> read_bounded_file_no_reparse(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& path,
    size_t max_bytes) {
    if (auto r = check_developer_chain_no_reparse(developer_root, path); !r.has_value()) {
        return std::unexpected(r.error());
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return std::optional<std::string>{std::nullopt};
        }
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed querying developer workspace file"));
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "developer workspace metadata file is invalid or reparse point"));
    }
    UniqueHandle h(CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr));
    if (!h.valid()) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed opening developer workspace metadata file"));
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h.value, &info) == FALSE ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "developer workspace handle rejected as reparse or directory"));
    }
    const uint64_t sz =
        (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | static_cast<uint64_t>(info.nFileSizeLow);
    if (sz > max_bytes) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "developer workspace metadata file exceeds size cap"));
    }
    std::string out(static_cast<size_t>(sz), '\0');
    size_t offset = 0u;
    while (offset < out.size()) {
        const DWORD to_read = static_cast<DWORD>(std::min<size_t>(out.size() - offset, 65536u));
        DWORD got = 0u;
        if (ReadFile(h.value, out.data() + offset, to_read, &got, nullptr) == FALSE || got == 0u) {
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed reading developer workspace metadata file"));
        }
        offset += got;
    }
    return std::optional<std::string>(std::move(out));
}

std::filesystem::path make_temp_sibling(const std::filesystem::path& final_path) {
    static std::atomic<uint64_t> g_tmp_seq{0u};
    const uint64_t seq = g_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    return final_path.parent_path() /
           (final_path.filename().string() + "." + std::to_string(GetCurrentProcessId()) + "." +
            std::to_string(GetCurrentThreadId()) + "." + std::to_string(seq) + ".tmp");
}

std::expected<void, RootWorkspaceError> move_replace_durable(
    const std::filesystem::path& tmp_path,
    const std::filesystem::path& final_path) {
    BOOL replaced = FALSE;
    for (int attempt = 0; attempt < 16; ++attempt) {
        replaced = MoveFileExW(
            tmp_path.c_str(),
            final_path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (replaced != FALSE) {
            break;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) {
            break;
        }
        Sleep(5u);
    }
    if (replaced == FALSE) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed durable atomic file replacement"));
    }
    return {};
}

std::expected<void, RootWorkspaceError> write_file_durable_atomic(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& final_path,
    std::string_view bytes) {
    if (auto d = ensure_dir_no_reparse(developer_root, final_path.parent_path()); !d.has_value()) {
        return d;
    }
    if (auto r = check_no_reparse_if_exists(final_path, false, true); !r.has_value()) {
        return r;
    }
    const auto tmp_path = make_temp_sibling(final_path);
    {
        UniqueHandle h(CreateFileW(
            tmp_path.c_str(),
            GENERIC_WRITE,
            0u,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
            nullptr));
        if (!h.valid()) {
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed creating temporary file under developer workspace"));
        }
        size_t offset = 0u;
        while (offset < bytes.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 65536u));
            DWORD written = 0u;
            if (WriteFile(h.value, bytes.data() + offset, chunk, &written, nullptr) == FALSE ||
                written != chunk) {
                h.reset();
                std::error_code ec;
                std::filesystem::remove(tmp_path, ec);
                return std::unexpected(make_err(
                    RootErrorCode::Incompatible,
                    "failed writing temporary file under developer workspace"));
            }
            offset += written;
        }
        if (FlushFileBuffers(h.value) == FALSE) {
            h.reset();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed flushing temporary file under developer workspace"));
        }
    }
    return move_replace_durable(tmp_path, final_path);
}

bool is_all_zero_buffer(const uint8_t* data, size_t len) noexcept {
    size_t i = 0u;
    while (i + sizeof(uint64_t) <= len) {
        uint64_t v = 0ULL;
        std::memcpy(&v, data + i, sizeof(v));
        if (v != 0ULL) {
            return false;
        }
        i += sizeof(uint64_t);
    }
    while (i < len) {
        if (data[i] != 0u) {
            return false;
        }
        ++i;
    }
    return true;
}

std::expected<void, RootWorkspaceError> copy_file_durable_atomic(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& src_path,
    const std::filesystem::path& dst_path,
    bool sparse_zero_skip) {
    if (auto src_ok = check_existing_regular_non_reparse(src_path, RootErrorCode::StockMissing, "source file");
        !src_ok.has_value()) {
        return src_ok;
    }
    if (auto d = ensure_dir_no_reparse(developer_root, dst_path.parent_path()); !d.has_value()) {
        return d;
    }
    if (auto r = check_no_reparse_if_exists(dst_path, false, true); !r.has_value()) {
        return r;
    }

    UniqueHandle h_src(CreateFileW(
        src_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr));
    if (!h_src.valid()) {
        return std::unexpected(make_err(
            RootErrorCode::StockMissing,
            "failed opening source file for developer generation"));
    }
    BY_HANDLE_FILE_INFORMATION src_info{};
    if (GetFileInformationByHandle(h_src.value, &src_info) == FALSE ||
        (src_info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "source file rejected as reparse or directory"));
    }
    LARGE_INTEGER src_size{};
    if (GetFileSizeEx(h_src.value, &src_size) == FALSE || src_size.QuadPart < 0) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed querying source file size"));
    }

    const auto tmp_path = make_temp_sibling(dst_path);
    {
        UniqueHandle h_dst(CreateFileW(
            tmp_path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0u,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
            nullptr));
        if (!h_dst.valid()) {
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed creating temporary file for developer generation"));
        }
        if (sparse_zero_skip) {
            DWORD br = 0u;
            (void)DeviceIoControl(h_dst.value, FSCTL_SET_SPARSE, nullptr, 0u, nullptr, 0u, &br, nullptr);
        }

        constexpr size_t kChunk = 1024u * 1024u;
        std::vector<uint8_t> buf(kChunk);
        auto copy_range = [&](uint64_t offset, uint64_t length) -> bool {
            uint64_t pos = offset;
            uint64_t rem = length;
            while (rem > 0u) {
                const DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(rem, kChunk));
                LARGE_INTEGER li{};
                li.QuadPart = static_cast<LONGLONG>(pos);
                if (SetFilePointerEx(h_src.value, li, nullptr, FILE_BEGIN) == FALSE) {
                    return false;
                }
                DWORD got = 0u;
                if (ReadFile(h_src.value, buf.data(), to_read, &got, nullptr) == FALSE || got == 0u) {
                    return false;
                }
                if (!sparse_zero_skip || !is_all_zero_buffer(buf.data(), got)) {
                    if (SetFilePointerEx(h_dst.value, li, nullptr, FILE_BEGIN) == FALSE) {
                        return false;
                    }
                    DWORD written = 0u;
                    if (WriteFile(h_dst.value, buf.data(), got, &written, nullptr) == FALSE ||
                        written != got) {
                        return false;
                    }
                }
                pos += got;
                rem -= got;
            }
            return true;
        };

        bool ok = true;
        const bool src_is_sparse =
            sparse_zero_skip && ((src_info.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0u);
        if (src_is_sparse && src_size.QuadPart > 0) {
            FILE_ALLOCATED_RANGE_BUFFER query{};
            query.FileOffset.QuadPart = 0;
            query.Length = src_size;
            std::array<FILE_ALLOCATED_RANGE_BUFFER, 64> ranges{};
            for (;;) {
                DWORD out_bytes = 0u;
                const BOOL ioctl_ok = DeviceIoControl(
                    h_src.value, FSCTL_QUERY_ALLOCATED_RANGES,
                    &query, sizeof(query),
                    ranges.data(), static_cast<DWORD>(ranges.size() * sizeof(FILE_ALLOCATED_RANGE_BUFFER)),
                    &out_bytes, nullptr);
                const DWORD err = ioctl_ok ? ERROR_SUCCESS : GetLastError();
                const size_t count = out_bytes / sizeof(FILE_ALLOCATED_RANGE_BUFFER);
                for (size_t i = 0u; i < count; ++i) {
                    const uint64_t off = static_cast<uint64_t>(ranges[i].FileOffset.QuadPart);
                    const uint64_t len = static_cast<uint64_t>(ranges[i].Length.QuadPart);
                    if (!copy_range(off, len)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
                if (err == ERROR_MORE_DATA && count > 0u) {
                    const LONGLONG next_off =
                        ranges[count - 1u].FileOffset.QuadPart + ranges[count - 1u].Length.QuadPart;
                    if (next_off >= src_size.QuadPart) {
                        break;
                    }
                    query.FileOffset.QuadPart = next_off;
                    query.Length.QuadPart = src_size.QuadPart - next_off;
                    continue;
                }
                if (err != ERROR_SUCCESS) {
                    ok = copy_range(0u, static_cast<uint64_t>(src_size.QuadPart));
                }
                break;
            }
        } else if (src_size.QuadPart > 0) {
            ok = copy_range(0u, static_cast<uint64_t>(src_size.QuadPart));
        }

        if (ok) {
            if (SetFilePointerEx(h_dst.value, src_size, nullptr, FILE_BEGIN) == FALSE ||
                SetEndOfFile(h_dst.value) == FALSE ||
                FlushFileBuffers(h_dst.value) == FALSE) {
                ok = false;
            }
        }
        if (!ok) {
            h_dst.reset();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed durable copy into developer generation"));
        }
    }
    return move_replace_durable(tmp_path, dst_path);
}

std::optional<uint64_t> parse_generation_dirname_wide(std::wstring_view name) noexcept {
    if (name.empty() || name[0] == L'0') {
        return std::nullopt;
    }
    uint64_t val = 0u;
    for (wchar_t ch : name) {
        if (ch < L'0' || ch > L'9') {
            return std::nullopt;
        }
        const uint64_t digit = static_cast<uint64_t>(ch - L'0');
        if (val > (kMaxRootSafeInt - digit) / 10u) {
            return std::nullopt;
        }
        val = val * 10u + digit;
    }
    return (val > 0u) ? std::optional<uint64_t>{val} : std::nullopt;
}

uint64_t scan_max_numeric_subdir(const std::filesystem::path& parent) noexcept {
    uint64_t max_id = 0u;
    std::error_code ec;
    if (!std::filesystem::is_directory(parent, ec) || ec) {
        return 0u;
    }
    std::filesystem::directory_iterator it(parent, ec);
    const std::filesystem::directory_iterator end;
    while (!ec && it != end) {
        std::error_code entry_ec;
        if (it->is_directory(entry_ec) && !entry_ec) {
            const auto parsed = parse_generation_dirname_wide(it->path().filename().native());
            if (parsed.has_value() && *parsed > max_id) {
                max_id = *parsed;
            }
        }
        it.increment(ec);
    }
    return max_id;
}

bool dir_has_any_entry(const std::filesystem::path& dir) noexcept {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) {
        return false;
    }
    std::filesystem::directory_iterator it(dir, ec);
    return !ec && it != std::filesystem::directory_iterator{};
}

std::expected<RootBootManifest, RootWorkspaceError> verify_generation_dir_intact(
    const std::filesystem::path& developer_root,
    std::string_view instance_uuid,
    uint64_t generation) {
    const auto gen_dir = ws_dir_for(developer_root, instance_uuid) / kGenerationsDir / std::to_string(generation);
    if (auto r = check_developer_chain_no_reparse(developer_root, gen_dir); !r.has_value()) {
        return std::unexpected(r.error());
    }
    if (auto rd = check_existing_regular_non_reparse(gen_dir / kRamdiskFile, RootErrorCode::AmbiguousPair, "generation ramdisk");
        !rd.has_value()) {
        return std::unexpected(rd.error());
    }
    if (auto ud = check_existing_regular_non_reparse(gen_dir / kUserdataFile, RootErrorCode::AmbiguousPair, "generation userdata");
        !ud.has_value()) {
        return std::unexpected(ud.error());
    }
    auto boot_bytes = read_bounded_file_no_reparse(
        developer_root, gen_dir / kBootManifestFile, kMaxRootJournalJsonBytes);
    if (!boot_bytes.has_value()) {
        return std::unexpected(boot_bytes.error());
    }
    if (!boot_bytes->has_value()) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "missing generation boot.json"));
    }
    auto parsed = parse_root_boot_manifest_json(**boot_bytes);
    if (!parsed.has_value()) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "invalid generation boot.json"));
    }
    if (parsed->instance_uuid != instance_uuid || parsed->generation != generation) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "generation boot.json identity mismatch"));
    }
    return *parsed;
}

std::expected<void, RootWorkspaceError> write_corrupt_journal_fault(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& op_path) {
    if (auto r = write_file_durable_atomic(developer_root, op_path, kCorruptJournalPayload); !r.has_value()) {
        return r;
    }
    return std::unexpected(make_err(
        RootErrorCode::AmbiguousPair,
        "simulated corrupt operation journal"));
}

std::expected<void, RootWorkspaceError> write_ambiguous_pointer_fault(
    const std::filesystem::path& developer_root,
    const std::filesystem::path& state_path,
    std::string_view instance_uuid,
    const std::optional<RootStateRecord>& prior_state,
    uint64_t epoch) {
    RootStateRecord amb{};
    amb.schema = kRootStatusSchemaVersion;
    amb.instance_uuid = std::string(instance_uuid);
    amb.selected_mode = prior_state.has_value() ? prior_state->selected_mode : RootMode::Stock;
    amb.generation = prior_state.has_value() ? prior_state->generation : 0u;
    amb.last_committed_generation =
        prior_state.has_value() ? prior_state->last_committed_generation : 0u;
    amb.epoch = std::max<uint64_t>(prior_state.has_value() ? prior_state->epoch : 0u, epoch);
    amb.ambiguous = true;
    auto json = serialize_root_state_json(amb);
    if (!json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, json.error()));
    }
    if (auto r = write_file_durable_atomic(developer_root, state_path, *json); !r.has_value()) {
        return r;
    }
    return std::unexpected(make_err(
        RootErrorCode::AmbiguousPair,
        "simulated ambiguous developer pointer"));
}

struct LoadedWorkspaceState {
    RootWorkspaceInspection insp{};
    std::optional<RootStateRecord> state_rec;
    std::optional<RootOperationRecord> op_rec;
};

std::expected<LoadedWorkspaceState, RootWorkspaceError> load_workspace_state(
    const std::filesystem::path& developer_root,
    std::string_view instance_uuid) {
    if (!is_valid_instance_uuid(instance_uuid)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance UUID"));
    }
    const auto ws_dir = ws_dir_for(developer_root, instance_uuid);
    if (auto r = check_developer_chain_no_reparse(developer_root, ws_dir); !r.has_value()) {
        return std::unexpected(r.error());
    }

    LoadedWorkspaceState out{};
    out.insp.instance_uuid = std::string(instance_uuid);

    const DWORD ws_attrs = GetFileAttributesW(ws_dir.c_str());
    if (ws_attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return out;
        }
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed querying developer workspace directory"));
    }
    if ((ws_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "developer workspace path is not a directory"));
    }
    out.insp.has_developer_dir = true;

    const auto gens_dir = ws_dir / kGenerationsDir;
    const auto pend_dir = ws_dir / kPendingDir;
    if (auto r = check_developer_chain_no_reparse(developer_root, gens_dir); !r.has_value()) {
        return std::unexpected(r.error());
    }
    if (auto r = check_developer_chain_no_reparse(developer_root, pend_dir); !r.has_value()) {
        return std::unexpected(r.error());
    }

    // Read state.json strictly.
    const auto state_raw = read_bounded_file_no_reparse(
        developer_root, ws_dir / kStateFile, kMaxRootJournalJsonBytes);
    if (!state_raw.has_value()) {
        if (state_raw.error().code == RootErrorCode::AmbiguousPair) {
            out.insp.journal_corrupt = true;
            out.insp.pointer_ambiguous = true;
            out.insp.phase = RootPhase::RecoveryRequired;
            out.insp.error_code = RootErrorCode::AmbiguousPair;
            return out;
        }
        return std::unexpected(state_raw.error());
    }
    if (state_raw->has_value()) {
        auto parsed = parse_root_state_json(**state_raw);
        if (!parsed.has_value() || parsed->instance_uuid != instance_uuid) {
            out.insp.journal_corrupt = true;
            out.insp.pointer_ambiguous = true;
            out.insp.phase = RootPhase::RecoveryRequired;
            out.insp.error_code = RootErrorCode::AmbiguousPair;
        } else {
            out.state_rec = *parsed;
            out.insp.epoch = parsed->epoch;
            out.insp.selected_mode = parsed->selected_mode;
            if (parsed->last_committed_generation > 0u) {
                out.insp.last_committed_generation = parsed->last_committed_generation;
            }
            if (parsed->ambiguous) {
                out.insp.pointer_ambiguous = true;
                out.insp.phase = RootPhase::RecoveryRequired;
                out.insp.error_code = RootErrorCode::AmbiguousPair;
            } else if (parsed->selected_mode == RootMode::Developer) {
                out.insp.committed_generation = parsed->generation;
                auto verified = verify_generation_dir_intact(developer_root, instance_uuid, parsed->generation);
                if (!verified.has_value()) {
                    if (verified.error().code == RootErrorCode::Incompatible) {
                        return std::unexpected(verified.error());
                    }
                    out.insp.pointer_ambiguous = true;
                    out.insp.phase = RootPhase::RecoveryRequired;
                    out.insp.error_code = RootErrorCode::AmbiguousPair;
                }
            }
        }
    }

    // Read operation.json strictly.
    const auto op_raw = read_bounded_file_no_reparse(
        developer_root, ws_dir / kOperationFile, kMaxRootJournalJsonBytes);
    if (!op_raw.has_value()) {
        if (op_raw.error().code == RootErrorCode::AmbiguousPair) {
            out.insp.journal_corrupt = true;
            out.insp.phase = RootPhase::RecoveryRequired;
            out.insp.error_code = RootErrorCode::AmbiguousPair;
            return out;
        }
        return std::unexpected(op_raw.error());
    }
    if (op_raw->has_value()) {
        auto parsed = parse_root_operation_json(**op_raw);
        if (!parsed.has_value() || parsed->instance_uuid != instance_uuid) {
            out.insp.journal_corrupt = true;
            out.insp.phase = RootPhase::RecoveryRequired;
            out.insp.error_code = RootErrorCode::AmbiguousPair;
        } else {
            out.op_rec = *parsed;
            out.insp.epoch = std::max(out.insp.epoch, parsed->epoch);
            if (!parsed->writer_exited && parsed->stage != RootOperationStage::Cancelled &&
                parsed->stage != RootOperationStage::Committed &&
                parsed->candidate_generation > 0u) {
                out.insp.pending_generation = parsed->candidate_generation;
            }
        }
    }

    // Never silently ignore orphan generation directories without state.json or operation.json.
    if (!out.state_rec.has_value() && !out.op_rec.has_value() &&
        !out.insp.journal_corrupt && !out.insp.pointer_ambiguous &&
        dir_has_any_entry(gens_dir)) {
        out.insp.pointer_ambiguous = true;
        out.insp.phase = RootPhase::RecoveryRequired;
        out.insp.error_code = RootErrorCode::AmbiguousPair;
    }

    if (out.insp.journal_corrupt || out.insp.pointer_ambiguous) {
        out.insp.phase = RootPhase::RecoveryRequired;
        out.insp.error_code = RootErrorCode::AmbiguousPair;
        return out;
    }

    if (out.op_rec.has_value()) {
        if (out.op_rec->writer_exited || out.op_rec->stage == RootOperationStage::Cancelled) {
            out.insp.phase = RootPhase::RecoveryRequired;
            out.insp.error_code = RootErrorCode::None;
        } else if (out.op_rec->kind == RootOperationKind::Stock) {
            out.insp.phase = RootPhase::Restoring;
        } else if (out.op_rec->stage == RootOperationStage::Booting) {
            out.insp.phase = RootPhase::Booting;
        } else if (out.op_rec->stage == RootOperationStage::Verifying) {
            out.insp.phase = RootPhase::Verifying;
        } else {
            out.insp.phase = RootPhase::Preparing;
        }
        return out;
    }

    if (out.insp.selected_mode == RootMode::Developer) {
        // Stopped developer pair awaits explicit resume/verification before reporting Active.
        out.insp.phase = RootPhase::RecoveryRequired;
        out.insp.error_code = RootErrorCode::None;
    } else {
        out.insp.phase = RootPhase::Off;
        out.insp.error_code = RootErrorCode::None;
    }
    return out;
}

std::expected<uint64_t, RootWorkspaceError> allocate_next_generation(
    const std::filesystem::path& developer_root,
    std::string_view instance_uuid,
    uint64_t current_epoch,
    const std::optional<RootStateRecord>& state_rec) {
    const auto ws_dir = ws_dir_for(developer_root, instance_uuid);
    uint64_t high = current_epoch;
    if (state_rec.has_value()) {
        high = std::max({high, state_rec->epoch, state_rec->generation, state_rec->last_committed_generation});
    }
    high = std::max(high, scan_max_numeric_subdir(ws_dir / kGenerationsDir));
    high = std::max(high, scan_max_numeric_subdir(ws_dir / kPendingDir));
    if (high >= kMaxRootSafeInt) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "generation counter exhausted"));
    }
    return high + 1u;
}

std::expected<void, RootWorkspaceError> stage_and_publish_generation(
    const std::filesystem::path& developer_root,
    std::string_view instance_uuid,
    uint64_t generation,
    const std::filesystem::path& ramdisk_src,
    const std::filesystem::path& userdata_src,
    const RootGenerationHashes& hashes) {
    const auto ws_dir = ws_dir_for(developer_root, instance_uuid);
    const auto pend_gen = ws_dir / kPendingDir / std::to_string(generation);
    const auto final_gen = ws_dir / kGenerationsDir / std::to_string(generation);

    if (auto d = ensure_dir_no_reparse(developer_root, ws_dir / kGenerationsDir); !d.has_value()) {
        return d;
    }
    if (auto d = ensure_dir_no_reparse(developer_root, pend_gen); !d.has_value()) {
        return d;
    }
    std::error_code ec;
    if (std::filesystem::exists(final_gen, ec)) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "target generation directory already exists"));
    }

    if (auto r = copy_file_durable_atomic(developer_root, ramdisk_src, pend_gen / kRamdiskFile, false);
        !r.has_value()) {
        return r;
    }
    if (auto u = copy_file_durable_atomic(developer_root, userdata_src, pend_gen / kUserdataFile, true);
        !u.has_value()) {
        return u;
    }

    RootBootManifest manifest{};
    manifest.schema = kRootStatusSchemaVersion;
    manifest.instance_uuid = std::string(instance_uuid);
    manifest.generation = generation;
    manifest.hashes = hashes;
    auto manifest_json = serialize_root_boot_manifest_json(manifest);
    if (!manifest_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, manifest_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root, pend_gen / kBootManifestFile, *manifest_json);
        !w.has_value()) {
        return w;
    }

    // Same-volume atomic directory rename without replacing any existing generation.
    if (MoveFileExW(pend_gen.c_str(), final_gen.c_str(), MOVEFILE_WRITE_THROUGH) == FALSE) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed atomically publishing developer generation"));
    }
    return {};
}

bool lock_matches_uuid(const InstanceLock& lock, std::string_view instance_uuid) noexcept {
    return lock.valid() &&
           !lock.instance_uuid().empty() &&
           lock.instance_uuid() == instance_uuid;
}

bool lock_matches_instance(
    const InstanceLock& lock,
    std::string_view instance_id,
    std::string_view instance_uuid) noexcept {
    return lock_matches_uuid(lock, instance_uuid) &&
           !lock.instance_id().empty() &&
           lock.instance_id() == instance_id;
}

} // namespace

bool win32_op_file_is_absent(DWORD attrs, DWORD last_error) noexcept {
    return attrs == INVALID_FILE_ATTRIBUTES &&
           (last_error == ERROR_FILE_NOT_FOUND || last_error == ERROR_PATH_NOT_FOUND);
}

RootWorkspaceStore::RootWorkspaceStore(std::filesystem::path developer_root)
    : developer_root_(std::move(developer_root)) {}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::inspect(
    std::string_view instance_uuid) const {
    std::lock_guard<std::mutex> guard(op_mu_);
    auto loaded = load_workspace_state(developer_root_, instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    return loaded->insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::begin_enable(
    const InstanceLock& lock,
    InstanceManager& mgr,
    std::string_view instance_id,
    const std::filesystem::path& derived_ramdisk,
    const std::filesystem::path& template_userdata,
    const RootGenerationHashes& hashes,
    std::string_view boot_id,
    RootFaultPoint fault) {
    if (!lock.valid() || lock.instance_id() != instance_id || lock.instance_uuid().empty()) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "exclusive InstanceLock required for target instance"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    auto cfg = mgr.load_stock_instance_strict(instance_id);
    if (!cfg.has_value()) {
        return std::unexpected(make_err(RootErrorCode::StockMissing, cfg.error()));
    }
    if (!is_valid_instance_uuid(cfg->instance_uuid) || !is_valid_instance_uuid(boot_id)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance or boot UUID"));
    }
    if (!lock_matches_instance(lock, instance_id, cfg->instance_uuid)) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "InstanceLock does not match target instance UUID"));
    }
    if (auto hv = validate_root_generation_hashes(hashes); !hv.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, hv.error()));
    }
    if (auto rd = check_existing_regular_non_reparse(derived_ramdisk, RootErrorCode::StockMissing, "derived ramdisk");
        !rd.has_value()) {
        return std::unexpected(rd.error());
    }
    if (auto ud = check_existing_regular_non_reparse(template_userdata, RootErrorCode::StockMissing, "template userdata");
        !ud.has_value()) {
        return std::unexpected(ud.error());
    }

    auto loaded = load_workspace_state(developer_root_, cfg->instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (loaded->insp.journal_corrupt || loaded->insp.pointer_ambiguous) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "workspace requires recovery"));
    }
    if (loaded->op_rec.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "another operation journal is present"));
    }
    if (loaded->insp.selected_mode == RootMode::Developer ||
        loaded->insp.last_committed_generation.has_value()) {
        return std::unexpected(make_err(
            RootErrorCode::Busy,
            "developer workspace already committed; use reopen or update"));
    }

    auto next_gen = allocate_next_generation(
        developer_root_, cfg->instance_uuid, loaded->insp.epoch, loaded->state_rec);
    if (!next_gen.has_value()) {
        return std::unexpected(next_gen.error());
    }

    const auto ws_dir = ws_dir_for(developer_root_, cfg->instance_uuid);
    const auto op_path = ws_dir / kOperationFile;
    const auto state_path = ws_dir / kStateFile;
    const bool is_retry =
        scan_max_numeric_subdir(ws_dir / kGenerationsDir) > 0u ||
        scan_max_numeric_subdir(ws_dir / kPendingDir) > 0u;

    RootOperationRecord op{};
    op.schema = kRootStatusSchemaVersion;
    op.instance_uuid = cfg->instance_uuid;
    op.kind = is_retry ? RootOperationKind::Retry : RootOperationKind::Enable;
    op.epoch = *next_gen;
    op.candidate_generation = *next_gen;
    op.source_generation = 0u;
    op.boot_id = std::string(boot_id);
    op.stage = RootOperationStage::Copying;
    op.writer_exited = false;

    auto op_json = serialize_root_operation_json(op);
    if (!op_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, op_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root_, op_path, *op_json); !w.has_value()) {
        return std::unexpected(w.error());
    }
    if (fault == RootFaultPoint::CorruptJournal) {
        if (auto f = write_corrupt_journal_fault(developer_root_, op_path); !f.has_value()) {
            return std::unexpected(f.error());
        }
    }

    if (auto pub = stage_and_publish_generation(
            developer_root_, cfg->instance_uuid, *next_gen, derived_ramdisk, template_userdata, hashes);
        !pub.has_value()) {
        return std::unexpected(pub.error());
    }

    op.stage = RootOperationStage::Published;
    auto pub_json = serialize_root_operation_json(op);
    if (!pub_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, pub_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root_, op_path, *pub_json); !w.has_value()) {
        return std::unexpected(w.error());
    }
    if (fault == RootFaultPoint::AmbiguousPair) {
        if (auto f = write_ambiguous_pointer_fault(
                developer_root_, state_path, cfg->instance_uuid, loaded->state_rec, *next_gen);
            !f.has_value()) {
            return std::unexpected(f.error());
        }
    }
    auto refreshed = load_workspace_state(developer_root_, cfg->instance_uuid);
    if (!refreshed.has_value()) {
        return std::unexpected(refreshed.error());
    }
    return refreshed->insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::begin_update(
    const InstanceLock& lock,
    std::string_view instance_uuid,
    uint64_t source_generation,
    const std::filesystem::path& derived_ramdisk,
    const RootGenerationHashes& hashes,
    std::string_view boot_id,
    RootFaultPoint fault) {
    if (!lock.valid()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "exclusive InstanceLock required"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    if (!is_valid_instance_uuid(instance_uuid) || !is_valid_instance_uuid(boot_id)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance or boot UUID"));
    }
    if (!lock_matches_uuid(lock, instance_uuid)) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "InstanceLock does not match target instance UUID"));
    }
    if (source_generation == 0u || source_generation > kMaxRootSafeInt) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid source generation"));
    }
    if (auto hv = validate_root_generation_hashes(hashes); !hv.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, hv.error()));
    }
    if (auto rd = check_existing_regular_non_reparse(derived_ramdisk, RootErrorCode::StockMissing, "derived ramdisk");
        !rd.has_value()) {
        return std::unexpected(rd.error());
    }

    auto loaded = load_workspace_state(developer_root_, instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (loaded->insp.journal_corrupt || loaded->insp.pointer_ambiguous) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "workspace requires recovery"));
    }
    if (loaded->op_rec.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "another operation journal is present"));
    }
    if (loaded->insp.selected_mode != RootMode::Developer ||
        loaded->insp.committed_generation != source_generation) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "source generation does not match committed pointer"));
    }

    const auto ws_dir = ws_dir_for(developer_root_, instance_uuid);
    const auto src_ud = ws_dir / kGenerationsDir / std::to_string(source_generation) / kUserdataFile;
    if (auto src_ok = verify_generation_dir_intact(developer_root_, instance_uuid, source_generation);
        !src_ok.has_value()) {
        return std::unexpected(src_ok.error());
    }

    auto next_gen = allocate_next_generation(
        developer_root_, instance_uuid, loaded->insp.epoch, loaded->state_rec);
    if (!next_gen.has_value()) {
        return std::unexpected(next_gen.error());
    }

    const auto op_path = ws_dir / kOperationFile;
    const auto state_path = ws_dir / kStateFile;
    RootOperationRecord op{};
    op.schema = kRootStatusSchemaVersion;
    op.instance_uuid = std::string(instance_uuid);
    op.kind = RootOperationKind::Update;
    op.epoch = *next_gen;
    op.candidate_generation = *next_gen;
    op.source_generation = source_generation;
    op.boot_id = std::string(boot_id);
    op.stage = RootOperationStage::Copying;
    op.writer_exited = false;

    auto op_json = serialize_root_operation_json(op);
    if (!op_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, op_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root_, op_path, *op_json); !w.has_value()) {
        return std::unexpected(w.error());
    }
    if (fault == RootFaultPoint::CorruptJournal) {
        if (auto f = write_corrupt_journal_fault(developer_root_, op_path); !f.has_value()) {
            return std::unexpected(f.error());
        }
    }

    if (auto pub = stage_and_publish_generation(
            developer_root_, instance_uuid, *next_gen, derived_ramdisk, src_ud, hashes);
        !pub.has_value()) {
        return std::unexpected(pub.error());
    }

    op.stage = RootOperationStage::Published;
    auto pub_json = serialize_root_operation_json(op);
    if (!pub_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, pub_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root_, op_path, *pub_json); !w.has_value()) {
        return std::unexpected(w.error());
    }
    if (fault == RootFaultPoint::AmbiguousPair) {
        if (auto f = write_ambiguous_pointer_fault(
                developer_root_, state_path, instance_uuid, loaded->state_rec, *next_gen);
            !f.has_value()) {
            return std::unexpected(f.error());
        }
    }
    auto refreshed = load_workspace_state(developer_root_, instance_uuid);
    if (!refreshed.has_value()) {
        return std::unexpected(refreshed.error());
    }
    return refreshed->insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::begin_reopen(
    const InstanceLock& lock,
    std::string_view instance_uuid,
    uint64_t target_generation,
    std::string_view boot_id) {
    if (!lock.valid()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "exclusive InstanceLock required"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    if (!is_valid_instance_uuid(instance_uuid) || !is_valid_instance_uuid(boot_id)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance or boot UUID"));
    }
    if (!lock_matches_uuid(lock, instance_uuid)) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "InstanceLock does not match target instance UUID"));
    }
    if (target_generation == 0u || target_generation > kMaxRootSafeInt) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid target generation"));
    }

    auto loaded = load_workspace_state(developer_root_, instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (loaded->insp.journal_corrupt || loaded->insp.pointer_ambiguous) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "workspace requires recovery"));
    }
    if (loaded->op_rec.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "another operation journal is present"));
    }
    if (loaded->insp.selected_mode != RootMode::Stock ||
        loaded->insp.last_committed_generation != target_generation) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "reopen target does not match last committed developer generation"));
    }
    if (auto verified = verify_generation_dir_intact(developer_root_, instance_uuid, target_generation);
        !verified.has_value()) {
        return std::unexpected(verified.error());
    }

    auto next_epoch = allocate_next_generation(
        developer_root_, instance_uuid, loaded->insp.epoch, loaded->state_rec);
    if (!next_epoch.has_value()) {
        return std::unexpected(next_epoch.error());
    }

    RootOperationRecord op{};
    op.schema = kRootStatusSchemaVersion;
    op.instance_uuid = std::string(instance_uuid);
    op.kind = RootOperationKind::Reopen;
    op.epoch = *next_epoch;
    op.candidate_generation = target_generation;
    op.source_generation = 0u;
    op.boot_id = std::string(boot_id);
    op.stage = RootOperationStage::Published;
    op.writer_exited = false;

    auto op_json = serialize_root_operation_json(op);
    if (!op_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, op_json.error()));
    }
    const auto op_path = ws_dir_for(developer_root_, instance_uuid) / kOperationFile;
    if (auto w = write_file_durable_atomic(developer_root_, op_path, *op_json); !w.has_value()) {
        return std::unexpected(w.error());
    }
    auto refreshed = load_workspace_state(developer_root_, instance_uuid);
    if (!refreshed.has_value()) {
        return std::unexpected(refreshed.error());
    }
    return refreshed->insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::commit_candidate(
    const InstanceLock& lock,
    std::string_view instance_uuid,
    std::string_view boot_id,
    bool runtime_responding,
    bool manager_verified,
    RootFaultPoint fault) {
    if (!lock.valid()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "exclusive InstanceLock required"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    if (!is_valid_instance_uuid(instance_uuid) || !is_valid_instance_uuid(boot_id)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance or boot UUID"));
    }
    if (!lock_matches_uuid(lock, instance_uuid)) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "InstanceLock does not match target instance UUID"));
    }

    auto loaded = load_workspace_state(developer_root_, instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (loaded->insp.journal_corrupt || loaded->insp.pointer_ambiguous) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "workspace requires recovery"));
    }
    if (!loaded->op_rec.has_value()) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "no pending operation to commit"));
    }
    const RootOperationRecord& op = *loaded->op_rec;
    if (op.kind == RootOperationKind::Stock || op.candidate_generation == 0u) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "pending operation is not a developer candidate"));
    }
    if (loaded->state_rec.has_value()) {
        const RootStateRecord& st = *loaded->state_rec;
        if (op.epoch <= st.epoch) {
            return std::unexpected(make_err(
                RootErrorCode::Busy,
                "stale operation epoch; reconcile workspace before committing"));
        }
        switch (op.kind) {
            case RootOperationKind::Enable:
            case RootOperationKind::Retry:
                if (st.selected_mode != RootMode::Stock || st.last_committed_generation != 0u) {
                    return std::unexpected(make_err(
                        RootErrorCode::AmbiguousPair,
                        "enable/retry candidate conflicts with committed state"));
                }
                break;
            case RootOperationKind::Update:
                if (st.selected_mode != RootMode::Developer ||
                    op.source_generation != st.generation ||
                    op.candidate_generation <= st.generation) {
                    return std::unexpected(make_err(
                        RootErrorCode::AmbiguousPair,
                        "update candidate generation does not advance committed state"));
                }
                break;
            case RootOperationKind::Reopen:
                if (st.selected_mode != RootMode::Stock ||
                    op.candidate_generation != st.last_committed_generation) {
                    return std::unexpected(make_err(
                        RootErrorCode::AmbiguousPair,
                        "reopen candidate does not match lastCommittedGeneration"));
                }
                break;
            case RootOperationKind::Stock:
            default:
                return std::unexpected(make_err(
                    RootErrorCode::Incompatible,
                    "pending operation kind is invalid for developer commit"));
        }
    } else if (op.kind != RootOperationKind::Enable && op.kind != RootOperationKind::Retry) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "update/reopen candidate requires existing state.json"));
    }
    if (op.writer_exited || op.stage == RootOperationStage::Cancelled) {
        return std::unexpected(make_err(RootErrorCode::Timeout, "candidate writer exited or was cancelled"));
    }
    if (op.boot_id != boot_id) {
        return std::unexpected(make_err(RootErrorCode::Busy, "bootId does not match pending candidate"));
    }
    if (op.stage != RootOperationStage::Published &&
        op.stage != RootOperationStage::Booting &&
        op.stage != RootOperationStage::Verifying) {
        return std::unexpected(make_err(RootErrorCode::Busy, "candidate is not ready to commit"));
    }
    if (!runtime_responding) {
        return std::unexpected(make_err(RootErrorCode::RuntimeUnavailable, "runtime signal is not responding"));
    }
    if (!manager_verified) {
        return std::unexpected(make_err(RootErrorCode::ManagerUnavailable, "manager signal is not verified"));
    }
    if (auto verified = verify_generation_dir_intact(developer_root_, instance_uuid, op.candidate_generation);
        !verified.has_value()) {
        return std::unexpected(verified.error());
    }

    const auto ws_dir = ws_dir_for(developer_root_, instance_uuid);
    const auto state_path = ws_dir / kStateFile;
    const auto op_path = ws_dir / kOperationFile;

    if (fault == RootFaultPoint::CorruptJournal) {
        if (auto f = write_corrupt_journal_fault(developer_root_, op_path); !f.has_value()) {
            return std::unexpected(f.error());
        }
    }
    if (fault == RootFaultPoint::AmbiguousPair) {
        if (auto f = write_ambiguous_pointer_fault(
                developer_root_, state_path, instance_uuid, loaded->state_rec, op.epoch);
            !f.has_value()) {
            return std::unexpected(f.error());
        }
    }
    if (fault == RootFaultPoint::BeforePointerReplace) {
        return std::unexpected(make_err(
            RootErrorCode::Timeout,
            "simulated crash before atomic state.json replacement"));
    }

    RootStateRecord next_state{};
    next_state.schema = kRootStatusSchemaVersion;
    next_state.instance_uuid = std::string(instance_uuid);
    next_state.selected_mode = RootMode::Developer;
    next_state.generation = op.candidate_generation;
    next_state.last_committed_generation = op.candidate_generation;
    next_state.epoch = op.epoch;
    next_state.ambiguous = false;

    auto state_json = serialize_root_state_json(next_state);
    if (!state_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, state_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root_, state_path, *state_json); !w.has_value()) {
        return std::unexpected(w.error());
    }

    if (fault == RootFaultPoint::AfterPointerReplace) {
        return std::unexpected(make_err(
            RootErrorCode::Timeout,
            "simulated crash after atomic state.json replacement"));
    }

    std::error_code ec;
    std::filesystem::remove(op_path, ec);
    if (ec) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed clearing operation.json after commit"));
    }

    RootWorkspaceInspection insp{};
    insp.instance_uuid = std::string(instance_uuid);
    insp.selected_mode = RootMode::Developer;
    insp.committed_generation = next_state.generation;
    insp.last_committed_generation = next_state.last_committed_generation;
    insp.pending_generation = std::nullopt;
    insp.phase = RootPhase::Active;
    insp.error_code = RootErrorCode::None;
    insp.has_developer_dir = true;
    insp.epoch = next_state.epoch;
    return insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::record_writer_exit(
    std::string_view instance_uuid,
    std::string_view boot_id) {
    if (!is_valid_instance_uuid(instance_uuid) || !is_valid_instance_uuid(boot_id)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance or boot UUID"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    auto loaded = load_workspace_state(developer_root_, instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (loaded->insp.journal_corrupt || loaded->insp.pointer_ambiguous) {
        return std::unexpected(make_err(RootErrorCode::AmbiguousPair, "workspace requires recovery"));
    }
    if (!loaded->op_rec.has_value()) {
        return loaded->insp;
    }
    if (loaded->op_rec->boot_id != boot_id) {
        // Stale writer exit must never affect a newer boot or commit.
        return loaded->insp;
    }
    const auto op_path = ws_dir_for(developer_root_, instance_uuid) / kOperationFile;
    const DWORD op_attrs = GetFileAttributesW(op_path.c_str());
    if (op_attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD op_err = GetLastError();
        if (win32_op_file_is_absent(op_attrs, op_err)) {
            // Never recreate operation.json if a commit/reconcile already cleared it.
            auto refreshed = load_workspace_state(developer_root_, instance_uuid);
            if (!refreshed.has_value()) {
                return std::unexpected(refreshed.error());
            }
            return refreshed->insp;
        }
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "operation.json attributes could not be verified while recording writer exit"));
    }
    if (auto r = check_no_reparse_if_exists(op_path, false, true); !r.has_value()) {
        return std::unexpected(r.error());
    }
    RootOperationRecord updated = *loaded->op_rec;
    updated.writer_exited = true;
    updated.stage = RootOperationStage::Cancelled;
    auto op_json = serialize_root_operation_json(updated);
    if (!op_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, op_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root_, op_path, *op_json); !w.has_value()) {
        return std::unexpected(w.error());
    }
    auto refreshed = load_workspace_state(developer_root_, instance_uuid);
    if (!refreshed.has_value()) {
        return std::unexpected(refreshed.error());
    }
    return refreshed->insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::evaluate_resume(
    std::string_view instance_uuid,
    bool runtime_responding,
    bool manager_verified) const {
    auto insp = inspect(instance_uuid);
    if (!insp.has_value()) {
        return insp;
    }
    if (insp->journal_corrupt || insp->pointer_ambiguous) {
        insp->phase = RootPhase::RecoveryRequired;
        insp->error_code = RootErrorCode::AmbiguousPair;
        return insp;
    }
    if (insp->selected_mode == RootMode::Stock) {
        insp->phase = RootPhase::Off;
        insp->error_code = RootErrorCode::None;
        return insp;
    }
    // Never roll back or modify developer userdata on runtime/manager loss.
    if (!runtime_responding) {
        insp->phase = RootPhase::Degraded;
        insp->error_code = RootErrorCode::RuntimeUnavailable;
    } else if (!manager_verified) {
        insp->phase = RootPhase::Degraded;
        insp->error_code = RootErrorCode::ManagerUnavailable;
    } else {
        insp->phase = RootPhase::Active;
        insp->error_code = RootErrorCode::None;
    }
    return insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::reconcile_after_crash(
    const InstanceLock& lock,
    std::string_view instance_uuid) {
    if (!lock.valid()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "exclusive InstanceLock required"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    if (!is_valid_instance_uuid(instance_uuid)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance UUID"));
    }
    if (!lock_matches_uuid(lock, instance_uuid)) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "InstanceLock does not match target instance UUID"));
    }
    auto loaded = load_workspace_state(developer_root_, instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (!loaded->insp.has_developer_dir) {
        return loaded->insp;
    }
    if (loaded->insp.journal_corrupt || loaded->insp.pointer_ambiguous) {
        // Preserve ALL generations and corrupt metadata untouched; offer offline stock recovery.
        loaded->insp.phase = RootPhase::RecoveryRequired;
        loaded->insp.error_code = RootErrorCode::AmbiguousPair;
        return loaded->insp;
    }

    if (loaded->op_rec.has_value()) {
        const auto state_path = ws_dir_for(developer_root_, instance_uuid) / kStateFile;
        if (!loaded->state_rec.has_value()) {
            // Persist an explicit clean Stock pointer with the monotonic epoch before clearing
            // the cancelled/crashed first-activation journal so isolated orphan generations are
            // preserved without making subsequent inspection look ambiguous.
            RootStateRecord baseline{};
            baseline.schema = kRootStatusSchemaVersion;
            baseline.instance_uuid = std::string(instance_uuid);
            baseline.selected_mode = RootMode::Stock;
            baseline.generation = 0u;
            baseline.last_committed_generation = 0u;
            baseline.epoch = loaded->op_rec->epoch;
            baseline.ambiguous = false;
            auto baseline_json = serialize_root_state_json(baseline);
            if (!baseline_json.has_value()) {
                return std::unexpected(make_err(RootErrorCode::Incompatible, baseline_json.error()));
            }
            if (auto w = write_file_durable_atomic(developer_root_, state_path, *baseline_json);
                !w.has_value()) {
                return std::unexpected(w.error());
            }
        } else if (loaded->op_rec->epoch > loaded->state_rec->epoch) {
            // Advance state.json epoch monotonically before clearing an uncommitted journal so
            // epoch never regresses across a crash before pointer replacement.
            RootStateRecord advanced = *loaded->state_rec;
            advanced.epoch = loaded->op_rec->epoch;
            advanced.ambiguous = false;
            auto advanced_json = serialize_root_state_json(advanced);
            if (!advanced_json.has_value()) {
                return std::unexpected(make_err(RootErrorCode::Incompatible, advanced_json.error()));
            }
            if (auto w = write_file_durable_atomic(developer_root_, state_path, *advanced_json);
                !w.has_value()) {
                return std::unexpected(w.error());
            }
        }
        const auto op_path = ws_dir_for(developer_root_, instance_uuid) / kOperationFile;
        if (auto r = check_no_reparse_if_exists(op_path, false, true); !r.has_value()) {
            return std::unexpected(r.error());
        }
        // Whether crash happened before or after state.json replacement, state.json is authoritative.
        // Never delete any generation or pending directory automatically.
        std::error_code ec;
        std::filesystem::remove(op_path, ec);
        if (ec) {
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed clearing stale operation.json during reconciliation"));
        }
    }
    auto refreshed = load_workspace_state(developer_root_, instance_uuid);
    if (!refreshed.has_value()) {
        return std::unexpected(refreshed.error());
    }
    return refreshed->insp;
}

std::expected<RootWorkspaceInspection, RootWorkspaceError> RootWorkspaceStore::switch_to_stock(
    const InstanceLock& lock,
    std::string_view instance_uuid) {
    if (!lock.valid()) {
        return std::unexpected(make_err(RootErrorCode::Busy, "exclusive InstanceLock required"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    if (!is_valid_instance_uuid(instance_uuid)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance UUID"));
    }
    if (!lock_matches_uuid(lock, instance_uuid)) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "InstanceLock does not match target instance UUID"));
    }
    auto loaded = load_workspace_state(developer_root_, instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (!loaded->insp.has_developer_dir) {
        return loaded->insp;
    }
    if (loaded->insp.journal_corrupt || loaded->insp.pointer_ambiguous) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "developer workspace ambiguous; preserve files and use offline stock recovery"));
    }

    auto next_epoch = allocate_next_generation(
        developer_root_, instance_uuid, loaded->insp.epoch, loaded->state_rec);
    if (!next_epoch.has_value()) {
        return std::unexpected(next_epoch.error());
    }

    uint64_t preserved_last_committed = 0u;
    if (loaded->state_rec.has_value()) {
        preserved_last_committed = std::max(
            loaded->state_rec->last_committed_generation,
            loaded->state_rec->selected_mode == RootMode::Developer
                ? loaded->state_rec->generation
                : 0u);
    }

    const auto ws_dir = ws_dir_for(developer_root_, instance_uuid);
    const auto state_path = ws_dir / kStateFile;
    RootStateRecord next_state{};
    next_state.schema = kRootStatusSchemaVersion;
    next_state.instance_uuid = std::string(instance_uuid);
    next_state.selected_mode = RootMode::Stock;
    next_state.generation = 0u;
    next_state.last_committed_generation = preserved_last_committed;
    next_state.epoch = *next_epoch;
    next_state.ambiguous = false;

    auto state_json = serialize_root_state_json(next_state);
    if (!state_json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, state_json.error()));
    }
    if (auto w = write_file_durable_atomic(developer_root_, state_path, *state_json); !w.has_value()) {
        return std::unexpected(w.error());
    }

    if (loaded->op_rec.has_value()) {
        const auto op_path = ws_dir / kOperationFile;
        if (auto r = check_no_reparse_if_exists(op_path, false, true); !r.has_value()) {
            return std::unexpected(r.error());
        }
        std::error_code ec;
        std::filesystem::remove(op_path, ec);
        if (ec) {
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed clearing stale operation.json while switching to Stock"));
        }
    }

    auto refreshed = load_workspace_state(developer_root_, instance_uuid);
    if (!refreshed.has_value()) {
        return std::unexpected(refreshed.error());
    }
    return refreshed->insp;
}

std::expected<RootBootPair, RootWorkspaceError> RootWorkspaceStore::select_stock_offline(
    const InstanceManager& mgr,
    std::string_view instance_id,
    const std::filesystem::path& stock_ramdisk) const {
    // Strictly independent of .developer/, ADB, and network. Never creates any disk.
    auto cfg = mgr.load_stock_instance_strict(instance_id);
    if (!cfg.has_value()) {
        return std::unexpected(make_err(RootErrorCode::StockMissing, cfg.error()));
    }
    if (stock_ramdisk.empty()) {
        return std::unexpected(make_err(RootErrorCode::StockMissing, "missing stock ramdisk path"));
    }
    if (auto rd = check_existing_regular_non_reparse(
            stock_ramdisk, RootErrorCode::StockMissing, "stock ramdisk");
        !rd.has_value()) {
        return std::unexpected(rd.error());
    }
    RootBootPair pair{};
    pair.mode = RootMode::Stock;
    pair.generation = 0u;
    pair.ramdisk_path = stock_ramdisk;
    pair.userdata_path = mgr.userdata_path(instance_id);
    pair.boot_hashes = std::nullopt;
    return pair;
}

std::expected<RootBootPair, RootWorkspaceError> RootWorkspaceStore::resolve_boot_pair(
    const InstanceManager& mgr,
    std::string_view instance_id,
    const std::filesystem::path& stock_ramdisk) const {
    auto cfg = mgr.load_stock_instance_strict(instance_id);
    if (!cfg.has_value()) {
        return std::unexpected(make_err(RootErrorCode::StockMissing, cfg.error()));
    }
    auto insp = inspect(cfg->instance_uuid);
    if (!insp.has_value()) {
        return std::unexpected(insp.error());
    }
    if (insp->journal_corrupt || insp->pointer_ambiguous) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "developer workspace ambiguous; use offline stock recovery"));
    }
    if (!insp->has_developer_dir || insp->selected_mode == RootMode::Stock ||
        !insp->committed_generation.has_value()) {
        return select_stock_offline(mgr, instance_id, stock_ramdisk);
    }
    const uint64_t gen = *insp->committed_generation;
    auto manifest = verify_generation_dir_intact(developer_root_, cfg->instance_uuid, gen);
    if (!manifest.has_value()) {
        return std::unexpected(manifest.error());
    }
    const auto gen_dir = ws_dir_for(developer_root_, cfg->instance_uuid) / kGenerationsDir / std::to_string(gen);
    RootBootPair pair{};
    pair.mode = RootMode::Developer;
    pair.generation = gen;
    pair.ramdisk_path = gen_dir / kRamdiskFile;
    pair.userdata_path = gen_dir / kUserdataFile;
    pair.boot_hashes = manifest->hashes;
    return pair;
}

std::expected<RootBootPair, RootWorkspaceError> RootWorkspaceStore::resolve_pending_boot_pair(
    const InstanceManager& mgr,
    std::string_view instance_id,
    std::string_view pending_boot_id) const {
    if (!is_valid_root_contract_uuid(pending_boot_id)) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible, "invalid pending activation boot UUID"));
    }
    auto cfg = mgr.load_stock_instance_strict(instance_id);
    if (!cfg.has_value()) {
        return std::unexpected(make_err(RootErrorCode::StockMissing, cfg.error()));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    auto loaded = load_workspace_state(developer_root_, cfg->instance_uuid);
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }
    if (!loaded->insp.has_developer_dir || loaded->insp.journal_corrupt ||
        loaded->insp.pointer_ambiguous) {
        return std::unexpected(make_err(
            RootErrorCode::AmbiguousPair,
            "developer workspace ambiguous; use offline stock recovery"));
    }
    if (!loaded->op_rec.has_value()) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible, "no pending activation journal found"));
    }
    const auto& op = *loaded->op_rec;
    if (op.stage != RootOperationStage::Published || op.boot_id != pending_boot_id ||
        op.candidate_generation == 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "pending activation journal does not match requested boot id or stage"));
    }
    auto manifest = verify_generation_dir_intact(
        developer_root_, cfg->instance_uuid, op.candidate_generation);
    if (!manifest.has_value()) {
        return std::unexpected(manifest.error());
    }
    const auto gen_dir = ws_dir_for(developer_root_, cfg->instance_uuid) /
                         kGenerationsDir / std::to_string(op.candidate_generation);
    RootBootPair pair{};
    pair.mode = RootMode::Developer;
    pair.generation = op.candidate_generation;
    pair.ramdisk_path = gen_dir / kRamdiskFile;
    pair.userdata_path = gen_dir / kUserdataFile;
    pair.boot_hashes = manifest->hashes;
    return pair;
}

std::expected<void, RootWorkspaceError> RootWorkspaceStore::write_live_status_snapshot(
    std::string_view instance_uuid,
    const RootStatusSnapshot& snapshot) const {
    if (!is_valid_instance_uuid(instance_uuid)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance UUID"));
    }
    if (snapshot.instance_id != instance_uuid) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible, "live status instance UUID mismatch"));
    }
    auto json = serialize_root_status_json(snapshot);
    if (!json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, json.error()));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    const auto ws_dir = ws_dir_for(developer_root_, instance_uuid);
    const DWORD attrs = GetFileAttributesW(ws_dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible, "developer workspace directory missing or unsafe"));
    }
    return write_file_durable_atomic(developer_root_, ws_dir / "live_status.json", *json);
}

std::expected<std::optional<RootLiveStatusRead>, RootWorkspaceError>
RootWorkspaceStore::read_live_status_snapshot(std::string_view instance_uuid) const {
    if (!is_valid_instance_uuid(instance_uuid)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance UUID"));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    const auto ws_dir = ws_dir_for(developer_root_, instance_uuid);
    const auto path = ws_dir / "live_status.json";
    auto raw = read_bounded_file_no_reparse(developer_root_, path, kMaxRootStatusJsonBytes);
    if (!raw.has_value()) {
        return std::unexpected(raw.error());
    }
    if (!raw->has_value()) {
        return std::optional<RootLiveStatusRead>{};
    }
    auto parsed = parse_root_status_json(**raw);
    if (!parsed.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, parsed.error()));
    }
    if (parsed->instance_id != instance_uuid) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible, "live status instance UUID mismatch"));
    }
    uint64_t age_ms = UINT64_MAX;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) != FALSE) {
        FILETIME now_ft{};
        GetSystemTimeAsFileTime(&now_ft);
        ULARGE_INTEGER u_now{};
        ULARGE_INTEGER u_mod{};
        u_now.LowPart = now_ft.dwLowDateTime;
        u_now.HighPart = now_ft.dwHighDateTime;
        u_mod.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        u_mod.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        if (u_now.QuadPart >= u_mod.QuadPart) {
            age_ms = (u_now.QuadPart - u_mod.QuadPart) / 10000ULL;
        } else if ((u_mod.QuadPart - u_now.QuadPart) <= 50000000ULL) {
            age_ms = 0u;
        }
    }
    return std::optional<RootLiveStatusRead>(RootLiveStatusRead{
        .snapshot = std::move(*parsed),
        .file_age_ms = age_ms,
    });
}

void RootWorkspaceStore::clear_live_status_snapshot(std::string_view instance_uuid) const noexcept {
    if (!is_valid_instance_uuid(instance_uuid)) {
        return;
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    const auto path = ws_dir_for(developer_root_, instance_uuid) / "live_status.json";
    if (!check_developer_chain_no_reparse(developer_root_, path).has_value() ||
        !check_no_reparse_if_exists(path, false, true).has_value()) {
        return;
    }
    std::error_code ec;
    (void)std::filesystem::remove(path, ec);
}

std::expected<void, RootWorkspaceError> RootWorkspaceStore::remove_developer_workspace(
    const InstanceManager& mgr,
    std::string_view instance_id) {
    if (!is_valid_instance_id(instance_id)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance id"));
    }
    std::error_code pre_ec;
    if (!std::filesystem::is_regular_file(mgr.config_path(instance_id), pre_ec) || pre_ec) {
        return std::unexpected(make_err(RootErrorCode::StockMissing, "instance does not exist"));
    }
    auto lock = mgr.acquire_lock(instance_id);
    if (!lock.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Busy, lock.error()));
    }
    std::lock_guard<std::mutex> guard(op_mu_);
    auto cfg = mgr.load_instance(instance_id);
    if (!cfg.has_value()) {
        return std::unexpected(make_err(RootErrorCode::StockMissing, cfg.error()));
    }
    if (!is_valid_instance_uuid(cfg->instance_uuid)) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, "invalid instance UUID"));
    }
    if (!lock->valid() || lock->instance_id() != instance_id ||
        (!lock->instance_uuid().empty() && lock->instance_uuid() != cfg->instance_uuid)) {
        return std::unexpected(make_err(
            RootErrorCode::Busy, "InstanceLock does not match target instance"));
    }
    const auto ws_dir = ws_dir_for(developer_root_, cfg->instance_uuid);
    if (auto tree_ok = check_tree_no_reparse(developer_root_, ws_dir); !tree_ok.has_value()) {
        return tree_ok;
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(ws_dir, ec);
    if (ec) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed checking developer workspace directory before removal"));
    }
    if (!exists) {
        return {};
    }
    std::filesystem::remove_all(ws_dir, ec);
    if (ec) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed removing developer workspace directory"));
    }
    return {};
}

namespace {

constexpr std::string_view kLoopbackPrefix = "127.0.0.1:";
constexpr uint32_t kStatusAdbTimeoutMs = 15000u;
constexpr size_t kStatusAdbMaxOutputBytes = 16384u;
constexpr size_t kUptimeAdbMaxOutputBytes = 4096u;
constexpr std::wstring_view kGuestStatusTmpPath = L"/data/misc/qivroot/status.json.tmp";
constexpr std::wstring_view kGuestStatusCommitCmd =
    L"chmod 0644 /data/misc/qivroot/status.json.tmp && "
    L"mv -f /data/misc/qivroot/status.json.tmp /data/misc/qivroot/status.json";
constexpr std::wstring_view kGuestStatusCleanupCmd =
    L"rm -f /data/misc/qivroot/status.json.tmp";

std::expected<uint16_t, RootWorkspaceError> parse_strict_loopback_serial(std::string_view serial) {
    if (!serial.starts_with(kLoopbackPrefix)) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "ADB serial must be strictly loopback 127.0.0.1:<port>"));
    }
    const std::string_view port_sv = serial.substr(kLoopbackPrefix.size());
    if (port_sv.empty() || port_sv.size() > 5u || port_sv[0] == '0') {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "ADB loopback port is empty, has leading zero, or exceeds 5 digits"));
    }
    uint32_t port_val = 0u;
    for (const char ch : port_sv) {
        if (ch < '0' || ch > '9') {
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "ADB loopback port contains non-digit character"));
        }
        port_val = port_val * 10u + static_cast<uint32_t>(ch - '0');
    }
    if (port_val == 0u || port_val > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "ADB loopback port is out of valid TCP range"));
    }
    return static_cast<uint16_t>(port_val);
}

struct ScopedTempStatusFile {
    std::filesystem::path path;

    ScopedTempStatusFile() = default;
    ~ScopedTempStatusFile() {
        reset();
    }

    ScopedTempStatusFile(const ScopedTempStatusFile&) = delete;
    ScopedTempStatusFile& operator=(const ScopedTempStatusFile&) = delete;

    ScopedTempStatusFile(ScopedTempStatusFile&& other) noexcept
        : path(std::move(other.path)) {
        other.path.clear();
    }
    ScopedTempStatusFile& operator=(ScopedTempStatusFile&& other) noexcept {
        if (this != &other) {
            reset();
            path = std::move(other.path);
            other.path.clear();
        }
        return *this;
    }

    void reset() noexcept {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            path.clear();
        }
    }
};

std::expected<ScopedTempStatusFile, RootWorkspaceError> write_temp_status_file(
    std::string_view payload) {
    std::error_code ec;
    const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path(ec);
    if (ec || tmp_dir.empty()) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed resolving temporary directory for status snapshot"));
    }
    uint64_t nonce = 0u;
    const NTSTATUS status = BCryptGenRandom(
        nullptr,
        reinterpret_cast<PUCHAR>(&nonce),
        static_cast<ULONG>(sizeof(nonce)),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (!BCRYPT_SUCCESS(status)) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed generating random nonce for temporary status file"));
    }
    static constexpr wchar_t kHexDigits[] = L"0123456789abcdef";
    std::wstring hex_nonce(16u, L'0');
    for (int i = 15; i >= 0; --i) {
        hex_nonce[static_cast<size_t>(i)] = kHexDigits[nonce & 0xFu];
        nonce >>= 4u;
    }

    ScopedTempStatusFile tmp;
    tmp.path = tmp_dir / (L"qivroot_status_" + std::to_wstring(GetCurrentProcessId()) +
                          L"_" + hex_nonce + L".json");
    UniqueHandle h(CreateFileW(
        tmp.path.c_str(),
        GENERIC_WRITE,
        0u,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
        nullptr));
    if (!h.valid()) {
        tmp.path.clear();
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed creating temporary status snapshot file"));
    }
    size_t offset = 0u;
    while (offset < payload.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(payload.size() - offset, 65536u));
        DWORD written = 0u;
        if (WriteFile(h.value, payload.data() + offset, chunk, &written, nullptr) == FALSE ||
            written != chunk) {
            return std::unexpected(make_err(
                RootErrorCode::Incompatible,
                "failed writing temporary status snapshot file"));
        }
        offset += written;
    }
    if (FlushFileBuffers(h.value) == FALSE) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "failed flushing temporary status snapshot file"));
    }
    h.reset();
    return tmp;
}

} // namespace

std::expected<uint64_t, std::string> parse_guest_uptime_ms(
    std::string_view uptime_text) noexcept {
    size_t pos = 0u;
    while (pos < uptime_text.size() && (uptime_text[pos] == ' ' || uptime_text[pos] == '\t')) {
        ++pos;
    }
    if (pos >= uptime_text.size()) {
        return std::unexpected(std::string("empty uptime"));
    }

    uint64_t seconds = 0u;
    size_t int_digits = 0u;
    while (pos < uptime_text.size()) {
        const char ch = uptime_text[pos];
        if (ch < '0' || ch > '9') {
            break;
        }
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (seconds > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
            return std::unexpected(std::string("overflow"));
        }
        seconds = seconds * 10u + digit;
        ++int_digits;
        ++pos;
    }
    if (int_digits == 0u) {
        return std::unexpected(std::string("bad uptime"));
    }

    uint64_t frac_ms = 0u;
    if (pos < uptime_text.size() && uptime_text[pos] == '.') {
        ++pos;
        size_t frac_digits = 0u;
        uint64_t scale = 100u;
        while (pos < uptime_text.size()) {
            const char ch = uptime_text[pos];
            if (ch < '0' || ch > '9') {
                break;
            }
            if (scale > 0u) {
                frac_ms += static_cast<uint64_t>(ch - '0') * scale;
                scale /= 10u;
            }
            ++frac_digits;
            ++pos;
        }
        if (frac_digits == 0u) {
            return std::unexpected(std::string("bad uptime"));
        }
    }

    if (pos < uptime_text.size()) {
        const char sep = uptime_text[pos];
        if (sep != ' ' && sep != '\t' && sep != '\r' && sep != '\n') {
            return std::unexpected(std::string("bad uptime"));
        }
    }

    if (seconds > std::numeric_limits<uint64_t>::max() / 1000u) {
        return std::unexpected(std::string("overflow"));
    }
    const uint64_t sec_ms = seconds * 1000u;
    if (frac_ms > std::numeric_limits<uint64_t>::max() - sec_ms) {
        return std::unexpected(std::string("overflow"));
    }
    return sec_ms + frac_ms;
}

std::expected<std::string, RootWorkspaceError> build_readonly_status_push_payload(
    const RootStatusSnapshot& snapshot,
    std::string_view serial) {
    if (auto port = parse_strict_loopback_serial(serial); !port.has_value()) {
        return std::unexpected(port.error());
    }
    if (auto valid = validate_root_status_snapshot(snapshot); !valid.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, valid.error()));
    }
    auto json = serialize_root_status_json(snapshot);
    if (!json.has_value()) {
        return std::unexpected(make_err(RootErrorCode::Incompatible, json.error()));
    }
    if (json->size() > kMaxRootStatusJsonBytes) {
        return std::unexpected(make_err(
            RootErrorCode::Incompatible,
            "status snapshot payload exceeds 4096-byte limit"));
    }
    return *json;
}

std::expected<uint64_t, std::string> read_guest_monotonic_ms(
    const PrivateAdbSupervisor& adb,
    std::string_view serial,
    const std::atomic<bool>* cancel) {
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        return std::unexpected("cancelled");
    }
    auto port = parse_strict_loopback_serial(serial);
    if (!port.has_value()) {
        return std::unexpected(port.error().message);
    }
    static constexpr std::array<std::wstring_view, 3> kArgs = {
        L"shell", L"cat", L"/proc/uptime",
    };
    auto res = adb.run_for_device(*port, kArgs, kStatusAdbTimeoutMs, kUptimeAdbMaxOutputBytes, cancel);
    if (!res.has_value()) {
        return std::unexpected("failed executing guest uptime read: " + res.error());
    }
    if (res->timed_out) {
        return std::unexpected("timed out reading guest /proc/uptime");
    }
    if (res->exit_code != 0) {
        return std::unexpected("guest /proc/uptime returned non-zero exit code");
    }
    return parse_guest_uptime_ms(res->stdout_text);
}

std::expected<void, RootWorkspaceError> publish_readonly_status_snapshot(
    const PrivateAdbSupervisor& adb,
    std::string_view serial,
    const RootStatusSnapshot& snapshot) {
    auto port = parse_strict_loopback_serial(serial);
    if (!port.has_value()) {
        return std::unexpected(port.error());
    }
    auto payload = build_readonly_status_push_payload(snapshot, serial);
    if (!payload.has_value()) {
        return std::unexpected(payload.error());
    }
    auto tmp_file = write_temp_status_file(*payload);
    if (!tmp_file.has_value()) {
        return std::unexpected(tmp_file.error());
    }

    const std::wstring local_path_w = tmp_file->path.wstring();
    const std::array<std::wstring_view, 3> push_args = {
        L"push", local_path_w, kGuestStatusTmpPath,
    };
    auto push_res = adb.run_for_device(*port, push_args, kStatusAdbTimeoutMs, kStatusAdbMaxOutputBytes);
    if (!push_res.has_value() || push_res->timed_out || push_res->exit_code != 0) {
        static constexpr std::array<std::wstring_view, 2> kCleanupArgs = {
            L"shell", kGuestStatusCleanupCmd,
        };
        auto cleanup_res = adb.run_for_device(*port, kCleanupArgs, kStatusAdbTimeoutMs, kStatusAdbMaxOutputBytes);
        std::string msg = push_res.has_value()
                              ? "adb push of status snapshot failed or timed out"
                              : ("adb push transport error: " + push_res.error());
        if (!cleanup_res.has_value() || cleanup_res->timed_out || cleanup_res->exit_code != 0) {
            msg += "; guest tmp cleanup failed";
        }
        return std::unexpected(make_err(RootErrorCode::RuntimeUnavailable, std::move(msg)));
    }

    static constexpr std::array<std::wstring_view, 2> kCommitArgs = {
        L"shell", kGuestStatusCommitCmd,
    };
    auto commit_res = adb.run_for_device(*port, kCommitArgs, kStatusAdbTimeoutMs, kStatusAdbMaxOutputBytes);
    if (!commit_res.has_value() || commit_res->timed_out || commit_res->exit_code != 0) {
        static constexpr std::array<std::wstring_view, 2> kCleanupArgs = {
            L"shell", kGuestStatusCleanupCmd,
        };
        auto cleanup_res = adb.run_for_device(*port, kCleanupArgs, kStatusAdbTimeoutMs, kStatusAdbMaxOutputBytes);
        std::string msg = commit_res.has_value()
                              ? "atomic guest commit of status snapshot failed or timed out"
                              : ("adb commit transport error: " + commit_res.error());
        if (!cleanup_res.has_value() || cleanup_res->timed_out || cleanup_res->exit_code != 0) {
            msg += "; guest tmp cleanup failed";
        }
        return std::unexpected(make_err(RootErrorCode::RuntimeUnavailable, std::move(msg)));
    }
    return {};
}

} // namespace qiv::app
