// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Phase 7A.5 S2.9 Validation Oracle libFuzzer harness.
// Drives QivPlayer's production VulkanWireDecoder + VulkanResourceTable + vulkan_cmd_replay +
// SPIRV-Tools validator + real VulkanSyncThread against Mesa Lavapipe with
// VK_LAYER_KHRONOS_validation enabled, aborting on ANY non-waived validation error or handle/quota leak.

#include "lavapipe_fixture.hpp"
#include "gfx/vulkan_wire_decoder.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

[[noreturn]] void oracle_fail(const char* msg, int line) noexcept {
    std::fprintf(stderr, "ORACLE_ASSERT line=%d: %s\n", line, msg);
    std::abort();
}

#define ORACLE_ASSERT(cond, msg)            \
    do {                                    \
        if (!(cond)) {                      \
            oracle_fail((msg), __LINE__);   \
        }                                   \
    } while (0)

std::unordered_set<std::string> g_waived_vuids;
qiv::test::LavapipeFixture* g_lvp = nullptr;

void load_waived_vuids() {
    const char* path = std::getenv("QIV_VK_WAIVED_VUIDS_FILE");
    if (path == nullptr || path[0] == '\0') {
        path = "guest/tests/fuzz_corpus/vk_wire/WAIVED_VUIDS.txt";
    }
    std::ifstream in(path);
    if (!in.is_open()) {
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        const size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == '#') {
            continue;
        }
        std::istringstream iss(line.substr(first));
        std::string vuid;
        if (iss >> vuid && !vuid.empty()) {
            g_waived_vuids.insert(std::move(vuid));
        }
    }
}

bool is_waived(const char* vuid) noexcept {
    if (vuid == nullptr || vuid[0] == '\0') {
        return false;
    }
    return g_waived_vuids.contains(vuid);
}

VKAPI_ATTR VkBool32 VKAPI_CALL on_validation(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*types*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* /*user*/) noexcept {
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) == 0u) {
        return VK_FALSE;
    }
    const char* vuid =
        (data != nullptr && data->pMessageIdName != nullptr) ? data->pMessageIdName : "";
    if (is_waived(vuid)) {
        return VK_FALSE;
    }
    std::fprintf(
        stderr,
        "ORACLE %s\n%s\n",
        vuid,
        (data != nullptr && data->pMessage != nullptr) ? data->pMessage : "(null)");
    std::fflush(stderr);
    std::abort();
}

void cleanup_fixture() noexcept {
    delete g_lvp;
    g_lvp = nullptr;
}

} // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
    load_waived_vuids();
    g_lvp = new qiv::test::LavapipeFixture(&on_validation, nullptr, "QivPlayerVkOracle");
    // Bound host fence/semaphore wait slices in oracle fuzzing so unsignaled waits never stall.
    g_lvp->svc.max_wait_ns = 2ULL * 1000ULL * 1000ULL;
    std::atexit(&cleanup_fixture);
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (g_lvp == nullptr || data == nullptr || size == 0u) {
        return 0;
    }

    qiv::gfx::VulkanWireDecoder dec(g_lvp->svc);
    std::vector<uint8_t> reply;
    reply.reserve(1024u);

    // Run valid v4 handshake so recorded and mutated streams reach deep decoder paths immediately.
    {
        qiv::gfx::VkWireWriter hw;
        const QivVkHandshakeRequest hs{};
        (void)hw.write_pod(hs);
        const auto hs_pkt = hw.finish_packet(QIV_VK_OP_QIV_QUERY_HOST_CAPS, 1ULL);
        (void)dec.dispatch_packet(hs_pkt, reply);
    }

    constexpr uint32_t kMaxPacketsPerInput = 2048u;
    size_t pos = 0u;
    uint32_t pkt_count = 0u;
    while (pos + sizeof(uint32_t) <= size && pkt_count < kMaxPacketsPerInput) {
        uint32_t pkt_len = 0u;
        std::memcpy(&pkt_len, data + pos, sizeof(pkt_len));
        pos += sizeof(uint32_t);
        if (pkt_len == 0u || pkt_len > size - pos) {
            break;
        }
        (void)dec.dispatch_packet(std::span<const uint8_t>(data + pos, pkt_len), reply);
        pos += pkt_len;
        ++pkt_count;
        if (dec.session_poisoned()) {
            break;
        }
    }

    dec.destroy_all();
    if (g_lvp->sync_thread != nullptr) {
        // Under heavy multi-worker CPU Lavapipe saturation, a legal submission may outlive
        // destroy_all()'s 2s production drain and retire asynchronously; wait for it so we
        // verify deferred teardown frees every handle to zero (real leaks still fail below).
        (void)g_lvp->sync_thread->wait_for_serial(g_lvp->sync_thread->submitted_serial(), 30000u);
    }

    ORACLE_ASSERT(
        g_lvp->live_handles.load(std::memory_order_acquire) == 0u,
        "live_vk_handles leaked after destroy_all()");
    ORACLE_ASSERT(
        g_lvp->reg->global_handles.load(std::memory_order_acquire) == 0u,
        "global_handles leaked after destroy_all()");
    ORACLE_ASSERT(
        g_lvp->reg->global_memory_bytes.load(std::memory_order_acquire) == 0ULL,
        "global_memory_bytes leaked after destroy_all()");
    ORACLE_ASSERT(
        g_lvp->reg->global_mapped_bytes.load(std::memory_order_acquire) == 0ULL,
        "global_mapped_bytes leaked after destroy_all()");
    return 0;
}
