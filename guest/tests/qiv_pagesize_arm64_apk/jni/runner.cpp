// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Strictly arm64-v8a NativeActivity runner for QivPageSizeArm64Apk (Phase 7B.1).
// Verifies sysconf(_SC_PAGESIZE) == 4096, dynamically loads both 4 KB-aligned
// (libqiv_ps_4k.so) and 16 KB-aligned (libqiv_ps_16k.so) ARM64 shared libraries,
// inspects their PT_LOAD p_align via dl_iterate_phdr + qiv_elf_page_audit.hpp,
// executes deterministic Gear-2 hot NEON/FP workloads, and logs QIV_PAGESIZE_OK.

#if !defined(__aarch64__)
#error "libqiv_ps_runner must compile strictly for arm64-v8a"
#endif

#include "qiv_elf_page_audit.hpp"

#include <android/log.h>
#include <android/native_activity.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char* kTag = "QivPageSizeArm64";
constexpr uint32_t kWorkloadIters = 8192u;

using LogPrintFn = int (*)(int, const char*, const char*, ...);
using WorkloadFn = uint32_t (*)(uint32_t);

LogPrintFn g_log_print = nullptr;

struct RunnerState {
    std::atomic<bool> done{false};
    std::thread worker;
};

bool ends_with(std::string_view hay, std::string_view suffix) noexcept {
    return hay.size() >= suffix.size() &&
           hay.substr(hay.size() - suffix.size()) == suffix;
}

struct PhdrProbe {
    const char* target_soname = nullptr;
    uint64_t min_align = 0ULL;
    uint64_t max_align = 0ULL;
    uint32_t load_count = 0u;
    bool found = false;
    std::string matched_path;
};

int on_phdr(struct dl_phdr_info* info, size_t /*size*/, void* data) {
    auto* probe = static_cast<PhdrProbe*>(data);
    if (probe == nullptr || info == nullptr || info->dlpi_name == nullptr) {
        return 0;
    }
    const std::string_view name(info->dlpi_name);
    if (!ends_with(name, probe->target_soname)) {
        return 0;
    }
    uint64_t min_a = 0ULL;
    uint64_t max_a = 0ULL;
    uint32_t loads = 0u;
    for (ElfW(Half) i = 0u; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) {
            continue;
        }
        const uint64_t a = static_cast<uint64_t>(ph.p_align);
        if (loads == 0u) {
            min_a = a;
            max_a = a;
        } else {
            if (a < min_a) {
                min_a = a;
            }
            if (a > max_a) {
                max_a = a;
            }
        }
        ++loads;
    }
    if (loads > 0u) {
        probe->found = true;
        probe->min_align = min_a;
        probe->max_align = max_a;
        probe->load_count = loads;
        probe->matched_path.assign(name);
        return 1;
    }
    return 0;
}

bool verify_elf_file_if_readable(const std::string& path, uint64_t expected_align) {
    if (path.empty() || path.find("!/") != std::string::npos) {
        return true; // Direct APK-embedded path; dl_iterate_phdr already validated in-memory phdrs.
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return true;
    }
    struct stat st {};
    bool ok = true;
    if (::fstat(fd, &st) == 0 && st.st_size >= 64 && st.st_size <= 4 * 1024 * 1024) {
        const size_t read_len = static_cast<size_t>(st.st_size < 65536 ? st.st_size : 65536);
        std::vector<uint8_t> buf(read_len, 0u);
        const ssize_t got = ::pread(fd, buf.data(), buf.size(), 0);
        if (got >= 64) {
            const auto summary = qiv::elf_audit::inspect_aarch64_elf_loads(
                std::span<const uint8_t>(buf.data(), static_cast<size_t>(got)));
            ok = summary.has_value() &&
                 qiv::elf_audit::is_compatible_with_4k_host_kernel(*summary) &&
                 summary->min_pt_load_align == expected_align &&
                 summary->max_pt_load_align == expected_align;
        }
    }
    ::close(fd);
    return ok;
}

void* open_sibling_library(const char* soname) {
    // Prefer the already-loaded instance registered via PageSizeActivity's System.loadLibrary().
    void* h = ::dlopen(soname, RTLD_NOW | RTLD_NOLOAD);
    if (h != nullptr) {
        return h;
    }
    Dl_info self_info{};
    if (::dladdr(reinterpret_cast<const void*>(&open_sibling_library), &self_info) != 0 &&
        self_info.dli_fname != nullptr) {
        const std::string self_path(self_info.dli_fname);
        const size_t slash = self_path.rfind('/');
        if (slash != std::string::npos) {
            const std::string full = self_path.substr(0u, slash + 1u) + soname;
            h = ::dlopen(full.c_str(), RTLD_NOW | RTLD_NOLOAD);
            if (h != nullptr) {
                return h;
            }
            h = ::dlopen(full.c_str(), RTLD_NOW);
            if (h != nullptr) {
                return h;
            }
        }
    }
    return ::dlopen(soname, RTLD_NOW);
}

void run_verification_worker(RunnerState* st) {
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size != static_cast<long>(qiv::elf_audit::kPageAlign4K)) {
        if (g_log_print != nullptr) {
            g_log_print(ANDROID_LOG_ERROR, kTag, "QIV_PAGESIZE_FAIL unexpected page_size=%ld", page_size);
        }
        st->done.store(true, std::memory_order_release);
        return;
    }

    void* h4k = open_sibling_library("libqiv_ps_4k.so");
    void* h16k = open_sibling_library("libqiv_ps_16k.so");
    if (h4k == nullptr || h16k == nullptr) {
        if (g_log_print != nullptr) {
            const char* err = ::dlerror();
            g_log_print(
                ANDROID_LOG_ERROR, kTag,
                "QIV_PAGESIZE_FAIL dlopen failed h4k=%p h16k=%p err=%s",
                h4k, h16k, err != nullptr ? err : "unknown");
        }
        st->done.store(true, std::memory_order_release);
        return;
    }

    auto load_sym = [](void* h, const char* sym) -> WorkloadFn {
        return reinterpret_cast<WorkloadFn>(::dlsym(h, sym));
    };
    WorkloadFn fn4k = load_sym(h4k, "qiv_ps_4k_workload");
    WorkloadFn fn16k = load_sym(h16k, "qiv_ps_16k_workload");
    if (fn4k == nullptr || fn16k == nullptr) {
        if (g_log_print != nullptr) {
            g_log_print(ANDROID_LOG_ERROR, kTag, "QIV_PAGESIZE_FAIL dlsym failed");
        }
        st->done.store(true, std::memory_order_release);
        return;
    }

    PhdrProbe p4k{};
    p4k.target_soname = "libqiv_ps_4k.so";
    ::dl_iterate_phdr(&on_phdr, &p4k);

    PhdrProbe p16k{};
    p16k.target_soname = "libqiv_ps_16k.so";
    ::dl_iterate_phdr(&on_phdr, &p16k);

    const bool phdr_ok =
        p4k.found && p16k.found &&
        p4k.min_align == qiv::elf_audit::kPageAlign4K &&
        p4k.max_align == qiv::elf_audit::kPageAlign4K &&
        p16k.min_align == qiv::elf_audit::kPageAlign16K &&
        p16k.max_align == qiv::elf_audit::kPageAlign16K &&
        verify_elf_file_if_readable(p4k.matched_path, qiv::elf_audit::kPageAlign4K) &&
        verify_elf_file_if_readable(p16k.matched_path, qiv::elf_audit::kPageAlign16K);

    if (!phdr_ok) {
        if (g_log_print != nullptr) {
            g_log_print(
                ANDROID_LOG_ERROR, kTag,
                "QIV_PAGESIZE_FAIL phdr mismatch p4k_found=%d p4k=%llu..%llu p16k_found=%d p16k=%llu..%llu",
                p4k.found ? 1 : 0,
                static_cast<unsigned long long>(p4k.min_align),
                static_cast<unsigned long long>(p4k.max_align),
                p16k.found ? 1 : 0,
                static_cast<unsigned long long>(p16k.min_align),
                static_cast<unsigned long long>(p16k.max_align));
        }
        st->done.store(true, std::memory_order_release);
        return;
    }

    // Run each ARM64 NEON/FP workload twice to verify deterministic execution and cross Gear-2 threshold.
    const uint32_t neon_4k_a = fn4k(kWorkloadIters);
    const uint32_t neon_4k_b = fn4k(kWorkloadIters);
    const uint32_t neon_16k_a = fn16k(kWorkloadIters);
    const uint32_t neon_16k_b = fn16k(kWorkloadIters);

    if (neon_4k_a == 0u || neon_4k_a != neon_4k_b ||
        neon_16k_a == 0u || neon_16k_a != neon_16k_b) {
        if (g_log_print != nullptr) {
            g_log_print(
                ANDROID_LOG_ERROR, kTag,
                "QIV_PAGESIZE_FAIL workload mismatch 4k=%08x/%08x 16k=%08x/%08x",
                neon_4k_a, neon_4k_b, neon_16k_a, neon_16k_b);
        }
        st->done.store(true, std::memory_order_release);
        return;
    }

    if (g_log_print != nullptr) {
        g_log_print(
            ANDROID_LOG_INFO, kTag,
            "QIV_PAGESIZE_OK page_size=%ld palign_4k=%llu palign_16k=%llu neon_4k=%08x neon_16k=%08x iters=%u",
            page_size,
            static_cast<unsigned long long>(p4k.min_align),
            static_cast<unsigned long long>(p16k.min_align),
            neon_4k_a,
            neon_16k_a,
            kWorkloadIters);
    }
    st->done.store(true, std::memory_order_release);
}

void on_destroy(ANativeActivity* activity) {
    std::unique_ptr<RunnerState> st(static_cast<RunnerState*>(activity->instance));
    activity->instance = nullptr;
    if (st != nullptr && st->worker.joinable()) {
        st->worker.join();
    }
}

} // namespace

extern "C" void ANativeActivity_onCreate(
    ANativeActivity* activity,
    void* /*savedState*/,
    size_t /*savedStateSize*/) {
    if (g_log_print == nullptr) {
        void* h_log = ::dlopen("liblog.so", RTLD_NOW);
        if (h_log != nullptr) {
            g_log_print = reinterpret_cast<LogPrintFn>(::dlsym(h_log, "__android_log_print"));
        }
    }
    auto st = std::make_unique<RunnerState>();
    RunnerState* raw_st = st.get();
    activity->instance = st.release();
    activity->callbacks->onDestroy = on_destroy;
    raw_st->worker = std::thread(run_verification_worker, raw_st);
}
