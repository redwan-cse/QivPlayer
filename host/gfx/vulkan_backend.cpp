// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gfx/shader_disk_cache.hpp"
#include "gfx/vulkan_device_pool.hpp"
#include "gfx/vulkan_resource_table.hpp"
#include "gfx/vulkan_wire_decoder.hpp"
#ifdef QIV_ENABLE_VK_WIRE_RECORDER
#include "gfx/vulkan_wire_recorder.hpp"
#endif
#include "gfx/vulkan_backend.hpp"

#include "vk_qiv_opcodes.h"
#include "vk_qiv_wire.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace qiv::gfx {

class VulkanAsgSession final : public qiv::devices::IAsgContextHandler {
public:
    VulkanAsgSession(
        VulkanBackend& vk_backend,
        AngleBackend* angle_backend,
        std::unique_ptr<qiv::devices::IAsgContextHandler> angle_fallback)
        : vk_backend_(vk_backend),
          angle_backend_(angle_backend),
          angle_fallback_(std::move(angle_fallback)) {}

    void run(qiv::devices::AsgContextChannel& channel) override {
        const auto* hdr = channel.header();
        const bool explicit_vk =
            (hdr != nullptr) && ((hdr->flags & VulkanBackend::kAsgFlagVulkanStream) != 0u);
        if (!explicit_vk && angle_fallback_) {
            angle_fallback_->run(channel);
            return;
        }

        // Drop the active-session count after the decoder has closed its table.
        // Native handles awaiting GPU completion remain owned by the backend.
        struct ActiveSessionGuard {
            std::atomic<uint32_t>& count;
            explicit ActiveSessionGuard(std::atomic<uint32_t>& c) noexcept : count(c) {
                count.fetch_add(1u, std::memory_order_acq_rel);
            }
            ~ActiveSessionGuard() noexcept {
                count.fetch_sub(1u, std::memory_order_acq_rel);
            }
        } session_guard{vk_backend_.vk_active_sessions_count_};

        auto decoder = vk_backend_.create_wire_decoder(angle_backend_, channel.principal());
        if (!decoder) {
            if (channel.header() != nullptr) {
                std::atomic_ref<uint32_t>(channel.header()->host_error)
                    .store(24u /* EMFILE */, std::memory_order_release);
                std::atomic_ref<uint32_t>(channel.header()->state)
                    .store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
                channel.notify_guest();
            }
            return;
        }
        auto& tbl = decoder->resource_table();
        tbl.set_external_stop_flag(channel.stop_flag_ptr());
        auto should_stop = [&channel, &tbl]() noexcept -> bool {
            return channel.stop_requested() || tbl.abort_requested() || tbl.is_destroyed();
        };

        std::vector<uint8_t> packet_buf;
        std::vector<uint8_t> reply_buf;
#ifdef QIV_ENABLE_VK_WIRE_RECORDER
        VulkanWireRecorder wire_recorder = VulkanWireRecorder::open_from_env(channel.ctx_id());
#endif

        auto wait_for_bytes = [&channel, &should_stop](size_t min_bytes) -> bool {
            while (!should_stop()) {
                if (channel.to_host().readable_bytes() >= min_bytes) {
                    return true;
                }
                // Dekker sleep: 0.0% idle host CPU when Vulkan ASG channel has no packets.
                channel.to_host().set_host_sleeping(true);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (channel.to_host().readable_bytes() >= min_bytes || should_stop()) {
                    channel.to_host().set_host_sleeping(false);
                    return !should_stop() && channel.to_host().readable_bytes() >= min_bytes;
                }
                (void)channel.wait_for_wakeup(INFINITE);
                channel.to_host().set_host_sleeping(false);
            }
            return false;
        };

        auto stream_reply = [&channel, &should_stop](std::span<const uint8_t> reply_bytes) -> bool {
            size_t sent = 0u;
            uint32_t spins = 0u;
            while (sent < reply_bytes.size() && !should_stop()) {
                const uint32_t writable = channel.from_host().writable_bytes();
                if (writable == 0u) {
                    if (spins == 0u || (spins & 15u) == 0u) {
                        channel.notify_guest();
                    }
                    if (++spins < 64u) {
                        std::this_thread::yield();
                    } else {
                        (void)channel.wait_for_wakeup(1u);
                    }
                    continue;
                }
                const size_t chunk = std::min<size_t>(reply_bytes.size() - sent, writable);
                bool unused_ring = false;
                if (channel.from_host().push(
                        std::as_bytes(reply_bytes.subspan(sent, chunk)),
                        unused_ring)) {
                    sent += chunk;
                    spins = 0u;
                    if (sent < reply_bytes.size() || writable == chunk) {
                        channel.notify_guest();
                    }
                }
            }
            if (sent < reply_bytes.size()) {
                return false;
            }
            channel.notify_guest();
            return true;
        };

        while (!should_stop()) {
            if (!wait_for_bytes(sizeof(QivVkPacketHeader))) {
                break;
            }
            uint8_t hdr_bytes[sizeof(QivVkPacketHeader)]{};
            if (channel.to_host().pop(std::as_writable_bytes(std::span(hdr_bytes))) !=
                sizeof(hdr_bytes)) {
                continue;
            }
            QivVkPacketHeader pkt{};
            std::memcpy(&pkt, hdr_bytes, sizeof(pkt));
            if (!qiv_vk_opcode_is_valid(pkt.opcode) ||
                pkt.packet_len < sizeof(QivVkPacketHeader) ||
                pkt.packet_len > kMaxVkPacketBytes) {
                if (channel.header() != nullptr) {
                    std::atomic_ref<uint32_t>(channel.header()->host_error)
                        .store(1u, std::memory_order_release);
                    std::atomic_ref<uint32_t>(channel.header()->state)
                        .store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
                }
                break;
            }
            packet_buf.resize(pkt.packet_len);
            std::memcpy(packet_buf.data(), hdr_bytes, sizeof(hdr_bytes));
            size_t read_so_far = sizeof(hdr_bytes);
            while (read_so_far < pkt.packet_len && !should_stop()) {
                const size_t avail = static_cast<size_t>(channel.to_host().readable_bytes());
                if (avail == 0u) {
                    if (!wait_for_bytes(1u)) {
                        break;
                    }
                    continue;
                }
                const size_t chunk = std::min<size_t>(pkt.packet_len - read_so_far, avail);
                const size_t got = channel.to_host().pop(
                    std::as_writable_bytes(std::span(packet_buf.data() + read_so_far, chunk)));
                read_so_far += got;
            }
            if (read_so_far < pkt.packet_len || should_stop()) {
                break;
            }

#ifdef QIV_ENABLE_VK_WIRE_RECORDER
            (void)wire_recorder.record(packet_buf);
#endif
            (void)decoder->dispatch_packet(packet_buf, reply_buf);
            if (pkt.opcode == QIV_VK_OP_QIV_SIGNAL_RELEASE_ANDROID_IMAGE &&
                channel.header() != nullptr) {
                QivVkReplyHeader rhdr{};
                if (validate_vk_reply_header(reply_buf.data(), reply_buf.size(), rhdr) &&
                    rhdr.vk_result == 0) {
                    std::atomic_ref<uint64_t>(channel.header()->frames_presented)
                        .fetch_add(1ULL, std::memory_order_relaxed);
                }
            }
            if (!stream_reply(reply_buf)) {
                break;
            }
            if (decoder->session_poisoned()) {
                vk_backend_.protocol_violation_count_.fetch_add(1ULL, std::memory_order_relaxed);
                if (channel.header() != nullptr) {
                    std::atomic_ref<uint32_t>(channel.header()->host_error)
                        .store(1u, std::memory_order_release);
                    std::atomic_ref<uint32_t>(channel.header()->state)
                        .store(QIV_ASG_CTX_STATE_ERROR, std::memory_order_release);
                }
                break;
            }
        }

        decoder->request_abort();
        decoder.reset();
    }

private:
    VulkanBackend& vk_backend_;
    AngleBackend* angle_backend_ = nullptr;
    std::unique_ptr<qiv::devices::IAsgContextHandler> angle_fallback_;
};

namespace {

HMODULE load_vulkan_dll() noexcept {
    static HMODULE mod = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return mod;
}

std::string format_vk_err(const char* step, VkResult res) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (VkResult %d)", step, static_cast<int>(res));
    return std::string(buf);
}

std::string format_hr_err(const char* step, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08X)", step, static_cast<unsigned>(hr));
    return std::string(buf);
}

void chain_pnext(void**& tail, void* node, void** node_pnext) noexcept {
    *node_pnext = nullptr;
    *tail = node;
    tail = node_pnext;
}

uint64_t encode_vk10_feature_bits(const VkPhysicalDeviceFeatures& f) noexcept {
    uint64_t bits = 0ULL;
    auto set = [&](VkBool32 v, uint64_t bit) {
        if (v == VK_TRUE) {
            bits |= bit;
        }
    };
    set(f.robustBufferAccess, kVkFeatRobustBufferAccess);
    set(f.fullDrawIndexUint32, kVkFeatFullDrawIndexUint32);
    set(f.imageCubeArray, kVkFeatImageCubeArray);
    set(f.independentBlend, kVkFeatIndependentBlend);
    set(f.geometryShader, kVkFeatGeometryShader);
    set(f.tessellationShader, kVkFeatTessellationShader);
    set(f.sampleRateShading, kVkFeatSampleRateShading);
    set(f.dualSrcBlend, kVkFeatDualSrcBlend);
    set(f.logicOp, kVkFeatLogicOp);
    set(f.multiDrawIndirect, kVkFeatMultiDrawIndirect);
    set(f.drawIndirectFirstInstance, kVkFeatDrawIndirectFirstInstance);
    set(f.depthClamp, kVkFeatDepthClamp);
    set(f.depthBiasClamp, kVkFeatDepthBiasClamp);
    set(f.fillModeNonSolid, kVkFeatFillModeNonSolid);
    set(f.depthBounds, kVkFeatDepthBounds);
    set(f.wideLines, kVkFeatWideLines);
    set(f.largePoints, kVkFeatLargePoints);
    set(f.alphaToOne, kVkFeatAlphaToOne);
    set(f.multiViewport, kVkFeatMultiViewport);
    set(f.samplerAnisotropy, kVkFeatSamplerAnisotropy);
    set(f.textureCompressionETC2, kVkFeatTextureCompressionETC2);
    set(f.textureCompressionASTC_LDR, kVkFeatTextureCompressionASTC_LDR);
    set(f.textureCompressionBC, kVkFeatTextureCompressionBC);
    set(f.occlusionQueryPrecise, kVkFeatOcclusionQueryPrecise);
    set(f.pipelineStatisticsQuery, kVkFeatPipelineStatisticsQuery);
    set(f.vertexPipelineStoresAndAtomics, kVkFeatVertexPipelineStoresAndAtomics);
    set(f.fragmentStoresAndAtomics, kVkFeatFragmentStoresAndAtomics);
    set(f.shaderTessellationAndGeometryPointSize, kVkFeatShaderTessellationAndGeometryPointSize);
    set(f.shaderImageGatherExtended, kVkFeatShaderImageGatherExtended);
    set(f.shaderStorageImageExtendedFormats, kVkFeatShaderStorageImageExtendedFormats);
    set(f.shaderStorageImageMultisample, kVkFeatShaderStorageImageMultisample);
    set(f.shaderStorageImageReadWithoutFormat, kVkFeatShaderStorageImageReadWithoutFormat);
    set(f.shaderStorageImageWriteWithoutFormat, kVkFeatShaderStorageImageWriteWithoutFormat);
    set(f.shaderUniformBufferArrayDynamicIndexing, kVkFeatShaderUniformBufferArrayDynamicIndexing);
    set(f.shaderSampledImageArrayDynamicIndexing, kVkFeatShaderSampledImageArrayDynamicIndexing);
    set(f.shaderStorageBufferArrayDynamicIndexing, kVkFeatShaderStorageBufferArrayDynamicIndexing);
    set(f.shaderStorageImageArrayDynamicIndexing, kVkFeatShaderStorageImageArrayDynamicIndexing);
    set(f.shaderClipDistance, kVkFeatShaderClipDistance);
    set(f.shaderCullDistance, kVkFeatShaderCullDistance);
    set(f.shaderFloat64, kVkFeatShaderFloat64);
    set(f.shaderInt64, kVkFeatShaderInt64);
    set(f.shaderInt16, kVkFeatShaderInt16);
    set(f.inheritedQueries, kVkFeatInheritedQueries);
    return bits;
}

VkPhysicalDeviceFeatures filter_backed_vk10_features(
    const VkPhysicalDeviceFeatures& sup,
    const VkPhysicalDeviceLimits& lim) noexcept {
    VkPhysicalDeviceFeatures out{};
    out.robustBufferAccess = sup.robustBufferAccess;
    out.fullDrawIndexUint32 = sup.fullDrawIndexUint32;
    out.imageCubeArray = sup.imageCubeArray;
    out.independentBlend = sup.independentBlend;
    const bool geom_limits_ok =
        lim.maxGeometryShaderInvocations >= 32u &&
        lim.maxGeometryInputComponents >= 64u &&
        lim.maxGeometryOutputComponents >= 64u &&
        lim.maxGeometryOutputVertices >= 256u &&
        lim.maxGeometryTotalOutputComponents >= 1024u;
    out.geometryShader = (sup.geometryShader == VK_TRUE && geom_limits_ok) ? VK_TRUE : VK_FALSE;
    const bool tess_limits_ok =
        lim.maxTessellationGenerationLevel >= 64u &&
        lim.maxTessellationPatchSize >= 32u &&
        lim.maxTessellationControlPerVertexInputComponents >= 64u &&
        lim.maxTessellationControlPerVertexOutputComponents >= 64u &&
        lim.maxTessellationControlPerPatchOutputComponents >= 120u &&
        lim.maxTessellationControlTotalOutputComponents >= 2048u &&
        lim.maxTessellationEvaluationInputComponents >= 64u &&
        lim.maxTessellationEvaluationOutputComponents >= 64u;
    out.tessellationShader =
        (sup.tessellationShader == VK_TRUE && tess_limits_ok) ? VK_TRUE : VK_FALSE;
    out.sampleRateShading =
        (sup.sampleRateShading == VK_TRUE && lim.subPixelInterpolationOffsetBits >= 4u)
            ? VK_TRUE
            : VK_FALSE;
    out.dualSrcBlend =
        (sup.dualSrcBlend == VK_TRUE && lim.maxFragmentDualSrcAttachments >= 1u)
            ? VK_TRUE
            : VK_FALSE;
    out.logicOp = sup.logicOp;
    out.multiDrawIndirect = sup.multiDrawIndirect;
    out.drawIndirectFirstInstance = sup.drawIndirectFirstInstance;
    out.depthClamp = sup.depthClamp;
    out.depthBiasClamp = sup.depthBiasClamp;
    out.fillModeNonSolid = sup.fillModeNonSolid;
    out.depthBounds = sup.depthBounds;
    out.wideLines =
        (sup.wideLines == VK_TRUE && lim.lineWidthRange[1] >= 8.0f &&
         lim.lineWidthGranularity <= 1.0f)
            ? VK_TRUE
            : VK_FALSE;
    out.largePoints =
        (sup.largePoints == VK_TRUE && lim.pointSizeRange[1] >= 64.0f &&
         lim.pointSizeGranularity <= 1.0f)
            ? VK_TRUE
            : VK_FALSE;
    out.alphaToOne = sup.alphaToOne;
    out.multiViewport = sup.multiViewport;
    out.samplerAnisotropy = sup.samplerAnisotropy;
    out.textureCompressionETC2 = sup.textureCompressionETC2;
    out.textureCompressionASTC_LDR = sup.textureCompressionASTC_LDR;
    out.textureCompressionBC = sup.textureCompressionBC;
    out.occlusionQueryPrecise = sup.occlusionQueryPrecise;
    out.pipelineStatisticsQuery = sup.pipelineStatisticsQuery;
    out.vertexPipelineStoresAndAtomics = sup.vertexPipelineStoresAndAtomics;
    out.fragmentStoresAndAtomics = sup.fragmentStoresAndAtomics;
    out.shaderTessellationAndGeometryPointSize =
        (sup.shaderTessellationAndGeometryPointSize == VK_TRUE &&
         (out.geometryShader == VK_TRUE || out.tessellationShader == VK_TRUE))
            ? VK_TRUE
            : VK_FALSE;
    out.shaderImageGatherExtended = sup.shaderImageGatherExtended;
    out.shaderStorageImageExtendedFormats = sup.shaderStorageImageExtendedFormats;
    constexpr VkSampleCountFlags kReqStorageMsaa = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    out.shaderStorageImageMultisample =
        (sup.shaderStorageImageMultisample == VK_TRUE &&
         (lim.storageImageSampleCounts & kReqStorageMsaa) == kReqStorageMsaa)
            ? VK_TRUE
            : VK_FALSE;
    out.shaderStorageImageReadWithoutFormat = sup.shaderStorageImageReadWithoutFormat;
    out.shaderStorageImageWriteWithoutFormat = sup.shaderStorageImageWriteWithoutFormat;
    out.shaderUniformBufferArrayDynamicIndexing = sup.shaderUniformBufferArrayDynamicIndexing;
    out.shaderSampledImageArrayDynamicIndexing = sup.shaderSampledImageArrayDynamicIndexing;
    out.shaderStorageBufferArrayDynamicIndexing = sup.shaderStorageBufferArrayDynamicIndexing;
    out.shaderStorageImageArrayDynamicIndexing = sup.shaderStorageImageArrayDynamicIndexing;
    out.shaderClipDistance = sup.shaderClipDistance;
    out.shaderCullDistance = sup.shaderCullDistance;
    out.shaderFloat64 = sup.shaderFloat64;
    out.shaderInt64 = sup.shaderInt64;
    out.shaderInt16 = sup.shaderInt16;
    out.inheritedQueries = sup.inheritedQueries;
    return out;
}

uint64_t encode_vk11_feature_bits(const VkPhysicalDeviceVulkan11Features& f) noexcept {
    uint64_t bits = 0ULL;
    auto set = [&](VkBool32 v, uint64_t bit) {
        if (v == VK_TRUE) {
            bits |= bit;
        }
    };
    set(f.storageBuffer16BitAccess, kVk11FeatStorageBuffer16BitAccess);
    set(f.uniformAndStorageBuffer16BitAccess, kVk11FeatUniformAndStorageBuffer16);
    set(f.storagePushConstant16, kVk11FeatStoragePushConstant16);
    set(f.storageInputOutput16, kVk11FeatStorageInputOutput16);
    set(f.multiview, kVk11FeatMultiview);
    set(f.shaderDrawParameters, kVk11FeatShaderDrawParameters);
    return bits;
}

VkPhysicalDeviceVulkan11Features filter_backed_vk11_features(
    const VkPhysicalDeviceVulkan11Features& sup) noexcept {
    VkPhysicalDeviceVulkan11Features out{};
    out.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    out.storageBuffer16BitAccess = sup.storageBuffer16BitAccess;
    out.uniformAndStorageBuffer16BitAccess = sup.uniformAndStorageBuffer16BitAccess;
    out.storagePushConstant16 = sup.storagePushConstant16;
    out.storageInputOutput16 = sup.storageInputOutput16;
    out.multiview = sup.multiview;
    out.shaderDrawParameters = sup.shaderDrawParameters;
    return out;
}

uint64_t encode_vk12_feature_bits(const VkPhysicalDeviceVulkan12Features& f) noexcept {
    uint64_t bits = 0ULL;
    auto set = [&](VkBool32 v, uint64_t bit) {
        if (v == VK_TRUE) {
            bits |= bit;
        }
    };
    set(f.samplerMirrorClampToEdge, kVk12FeatSamplerMirrorClampToEdge);
    set(f.drawIndirectCount, kVk12FeatDrawIndirectCount);
    set(f.storageBuffer8BitAccess, kVk12FeatStorageBuffer8BitAccess);
    set(f.uniformAndStorageBuffer8BitAccess, kVk12FeatUniformAndStorageBuffer8Bit);
    set(f.storagePushConstant8, kVk12FeatStoragePushConstant8);
    set(f.shaderFloat16, kVk12FeatShaderFloat16);
    set(f.shaderInt8, kVk12FeatShaderInt8);
    // descriptorIndexing (and its 12 mandatory Vulkan 1.2 sub-features incl.
    // VkDescriptorSetLayoutBindingFlagsCreateInfo UPDATE_AFTER_BIND/PARTIALLY_BOUND) and
    // samplerFilterMinmax are unbacked on the wire/decoder (dEQP-VK.info.device_mandatory_features).
    set(f.scalarBlockLayout, kVk12FeatScalarBlockLayout);
    set(f.imagelessFramebuffer, kVk12FeatImagelessFramebuffer);
    set(f.uniformBufferStandardLayout, kVk12FeatUniformBufferStandardLayout);
    set(f.shaderSubgroupExtendedTypes, kVk12FeatShaderSubgroupExtendedTypes);
    set(f.separateDepthStencilLayouts, kVk12FeatSeparateDepthStencilLayouts);
    set(f.hostQueryReset, kVk12FeatHostQueryReset);
    set(f.timelineSemaphore, kVk12FeatTimelineSemaphore);
    set(f.vulkanMemoryModel, kVk12FeatVulkanMemoryModel);
    set(f.vulkanMemoryModelDeviceScope, kVk12FeatVulkanMemoryModelDeviceScope);
    set(f.subgroupBroadcastDynamicId, kVk12FeatSubgroupBroadcastDynamicId);
    set(f.bufferDeviceAddress, kVk12FeatBufferDeviceAddress);
    return bits;
}

VkPhysicalDeviceVulkan12Features filter_backed_vk12_features(
    const VkPhysicalDeviceVulkan12Features& sup) noexcept {
    VkPhysicalDeviceVulkan12Features out{};
    out.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    out.samplerMirrorClampToEdge = sup.samplerMirrorClampToEdge;
    out.drawIndirectCount = sup.drawIndirectCount;
    out.storageBuffer8BitAccess = sup.storageBuffer8BitAccess;
    out.uniformAndStorageBuffer8BitAccess = sup.uniformAndStorageBuffer8BitAccess;
    out.storagePushConstant8 = sup.storagePushConstant8;
    out.shaderFloat16 = sup.shaderFloat16;
    out.shaderInt8 = sup.shaderInt8;
    // VkDescriptorSetLayoutBindingFlagsCreateInfo and mandatory Vulkan 1.2 descriptorIndexing
    // sub-features are unbacked on the wire/decoder (S2.8 / S6.1 dEQP-VK.info.device_mandatory_features).
    out.descriptorIndexing = VK_FALSE;
    out.runtimeDescriptorArray = VK_FALSE;
    // SamplerReductionModeCreateInfo is unbacked on the wire/decoder.
    out.samplerFilterMinmax = VK_FALSE;
    out.scalarBlockLayout = sup.scalarBlockLayout;
    out.imagelessFramebuffer = sup.imagelessFramebuffer;
    out.uniformBufferStandardLayout = sup.uniformBufferStandardLayout;
    out.shaderSubgroupExtendedTypes = sup.shaderSubgroupExtendedTypes;
    out.separateDepthStencilLayouts = sup.separateDepthStencilLayouts;
    out.hostQueryReset = sup.hostQueryReset;
    out.timelineSemaphore = sup.timelineSemaphore;
    out.vulkanMemoryModel = sup.vulkanMemoryModel;
    out.vulkanMemoryModelDeviceScope = sup.vulkanMemoryModelDeviceScope;
    out.subgroupBroadcastDynamicId = sup.subgroupBroadcastDynamicId;
    out.bufferDeviceAddress = sup.bufferDeviceAddress;
    return out;
}

uint64_t encode_vk13_feature_bits(const VkPhysicalDeviceVulkan13Features& f) noexcept {
    uint64_t bits = 0ULL;
    auto set = [&](VkBool32 v, uint64_t bit) {
        if (v == VK_TRUE) {
            bits |= bit;
        }
    };
    set(f.robustImageAccess, kVk13FeatRobustImageAccess);
    set(f.inlineUniformBlock, kVk13FeatInlineUniformBlock);
    // descriptorBindingInlineUniformBlockUpdateAfterBind and textureCompressionASTC_HDR remain unbacked.
    set(f.pipelineCreationCacheControl, kVk13FeatPipelineCreationCacheControl);
    set(f.privateData, kVk13FeatPrivateData);
    set(f.shaderDemoteToHelperInvocation, kVk13FeatShaderDemoteToHelperInvocation);
    set(f.shaderTerminateInvocation, kVk13FeatShaderTerminateInvocation);
    set(f.subgroupSizeControl, kVk13FeatSubgroupSizeControl);
    set(f.computeFullSubgroups, kVk13FeatComputeFullSubgroups);
    set(f.synchronization2, kVk13FeatSynchronization2);
    set(f.shaderZeroInitializeWorkgroupMemory, kVk13FeatShaderZeroInitializeWorkgroupMem);
    set(f.dynamicRendering, kVk13FeatDynamicRendering);
    set(f.shaderIntegerDotProduct, kVk13FeatShaderIntegerDotProduct);
    set(f.maintenance4, kVk13FeatMaintenance4);
    return bits;
}

VkPhysicalDeviceVulkan13Features filter_backed_vk13_features(
    const VkPhysicalDeviceVulkan13Features& sup) noexcept {
    VkPhysicalDeviceVulkan13Features out{};
    out.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    out.robustImageAccess = sup.robustImageAccess;
    out.inlineUniformBlock = sup.inlineUniformBlock;
    // UPDATE_AFTER_BIND inline uniform block remains unbacked.
    out.descriptorBindingInlineUniformBlockUpdateAfterBind = VK_FALSE;
    out.pipelineCreationCacheControl = sup.pipelineCreationCacheControl;
    out.privateData = sup.privateData;
    out.shaderDemoteToHelperInvocation = sup.shaderDemoteToHelperInvocation;
    out.shaderTerminateInvocation = sup.shaderTerminateInvocation;
    out.subgroupSizeControl = sup.subgroupSizeControl;
    out.computeFullSubgroups = sup.computeFullSubgroups;
    out.synchronization2 = sup.synchronization2;
    out.textureCompressionASTC_HDR = VK_FALSE;
    out.shaderZeroInitializeWorkgroupMemory = sup.shaderZeroInitializeWorkgroupMemory;
    out.dynamicRendering = sup.dynamicRendering;
    out.shaderIntegerDotProduct = sup.shaderIntegerDotProduct;
    out.maintenance4 = sup.maintenance4;
    return out;
}

VKAPI_ATTR VkBool32 VKAPI_CALL vulkan_debug_utils_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT message_types,
    const VkDebugUtilsMessengerCallbackDataEXT* callback_data,
    void* user_data) noexcept {
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0u &&
        (message_types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) != 0u) {
        if (auto* count = static_cast<std::atomic<uint64_t>*>(user_data)) {
            count->fetch_add(1ULL, std::memory_order_acq_rel);
        }
        const char* msg = (callback_data != nullptr && callback_data->pMessage != nullptr)
                              ? callback_data->pMessage
                              : "(no message)";
        std::fprintf(stderr, "[QivVulkan][ValidationError] %s\n", msg);
    }
    return VK_FALSE;
}

[[nodiscard]] bool has_instance_layers_env() noexcept {
    char buf[16]{};
    const DWORD n = GetEnvironmentVariableA("VK_INSTANCE_LAYERS", buf, static_cast<DWORD>(sizeof(buf)));
    return n > 0u;
}

} // namespace

struct VulkanBackend::Impl {
    struct SharedColorBuffer {
        uint32_t width = 0u;
        uint32_t height = 0u;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> d3d_srv;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;
        VkImage vk_image = VK_NULL_HANDLE;
        VkDeviceMemory vk_memory = VK_NULL_HANDLE;
        VkImageView vk_view = VK_NULL_HANDLE;
        VkFramebuffer vk_fb = VK_NULL_HANDLE;
        uint64_t last_submitted_serial = 0ULL;
    };

    QivVkDispatchTable vk{};
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT = nullptr;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t graphics_queue_family = UINT32_MAX;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    PFN_vkCreatePipelineCache vkCreatePipelineCache = nullptr;
    PFN_vkGetPipelineCacheData vkGetPipelineCacheData = nullptr;
    PFN_vkDestroyPipelineCache vkDestroyPipelineCache = nullptr;
    uint32_t phys_vendor_id = 0u;
    uint32_t phys_device_id = 0u;
    uint32_t phys_api_version = 0u;
    std::array<uint8_t, 16> pipeline_cache_uuid{};
    std::filesystem::path shader_cache_dir;
    std::shared_ptr<IBlobCacheStore> external_blob_cache;
    size_t shader_cache_max_bytes = 64u * 1024u * 1024u;
    VkPhysicalDeviceMemoryProperties memory_properties{};
    uint32_t device_local_type_index = UINT32_MAX;
    uint32_t host_coherent_type_index = UINT32_MAX;
    uint32_t device_local_type_mask = 0u;
    uint32_t host_coherent_type_mask = 0u;
    uint64_t non_coherent_atom_size = 64ULL;
    uint64_t max_buffer_size = 1ULL << 30;
    VkPhysicalDeviceLimits device_limits{};
    bool has_device_limits = false;
    uint32_t subgroup_supported_operations = 0u;
    bool host_native_etc2 = false;
    bool host_native_astc_ldr = false;
    bool timeline_semaphore_enabled = false;
    bool dynamic_rendering_enabled = false;
    bool imageless_framebuffer_enabled = false;
    bool inline_uniform_block_enabled = false;
    bool extended_dynamic_state_enabled = false;
    bool extended_dynamic_state2_enabled = false;
    bool bda_enabled = false;
    bool subgroup_size_control_enabled = false;
    bool compute_full_subgroups_enabled = false;
    PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress = nullptr;
    QivVkHostCapsPayload host_caps{};

    struct DeviceCreateTemplate {
        uint32_t effective_api = VK_API_VERSION_1_1;
        VkPhysicalDeviceFeatures2 enabled_f2{};
        VkPhysicalDeviceVulkan11Features enabled_11{};
        VkPhysicalDeviceVulkan12Features enabled_12{};
        VkPhysicalDeviceVulkan13Features enabled_13{};
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT enabled_eds{};
        VkPhysicalDeviceExtendedDynamicState2FeaturesEXT enabled_eds2{};
        VkPhysicalDevice16BitStorageFeatures en_16bit{};
        VkPhysicalDeviceMultiviewFeatures en_mv{};
        VkPhysicalDeviceShaderDrawParametersFeatures en_sdp{};
        VkPhysicalDeviceTimelineSemaphoreFeatures en_tl{};
        VkPhysicalDeviceShaderFloat16Int8Features en_f16i8{};
        VkPhysicalDeviceImagelessFramebufferFeatures en_imfb{};
        VkPhysicalDeviceHostQueryResetFeatures en_hqr{};
        VkPhysicalDeviceSynchronization2Features en_sync2{};
        VkPhysicalDeviceDynamicRenderingFeatures en_dynren{};
        VkPhysicalDeviceInlineUniformBlockFeatures en_iub{};
        VkPhysicalDeviceMaintenance4Features en_m4{};
        std::vector<std::string> enabled_ext_names;
    } device_template;

    std::unique_ptr<VkDevicePool> device_pool;
    std::unique_ptr<VulkanSyncThread> sync_thread;
    std::shared_ptr<VulkanSessionRegistry> session_registry =
        std::make_shared<VulkanSessionRegistry>();
    std::mutex lifecycle_mutex;
    std::mutex pipeline_cache_mutex;
    uint64_t periodic_save_threshold = 64ULL;
    uint32_t periodic_save_min_interval_ms = 30000u;
    uint64_t pipelines_since_last_save = 0ULL;
    std::chrono::steady_clock::time_point last_periodic_save_at{};
    std::mutex queue_mutex;
    std::mutex cmd_pool_mutex;
    std::mutex transcoder_mutex;
    mutable std::mutex cb_mutex;
    uint32_t next_cb_id = 1u;
    std::unordered_map<uint32_t, SharedColorBuffer> color_buffers;
    std::atomic<bool> shut_down{false};

    bool save_pipeline_cache_locked(std::atomic<uint64_t>& out_cache_bytes) noexcept {
        if (device == VK_NULL_HANDLE || pipeline_cache == VK_NULL_HANDLE ||
            (shader_cache_dir.empty() && external_blob_cache == nullptr) ||
            vkGetPipelineCacheData == nullptr) {
            return false;
        }
        size_t data_size = 0u;
        if (vkGetPipelineCacheData(device, pipeline_cache, &data_size, nullptr) != VK_SUCCESS ||
            data_size < 32u || data_size > shader_cache_max_bytes) {
            return false;
        }
        std::vector<uint8_t> blob(data_size);
        if (vkGetPipelineCacheData(device, pipeline_cache, &data_size, blob.data()) != VK_SUCCESS ||
            data_size < 32u) {
            return false;
        }
        blob.resize(data_size);
        const bool ok = (external_blob_cache != nullptr)
                            ? external_blob_cache->save_named_blob("vk_pipeline_cache.bin", blob)
                            : write_file_atomic(shader_cache_dir / "vk_pipeline_cache.bin", blob);
        if (!ok) {
            return false;
        }
        out_cache_bytes.store(blob.size(), std::memory_order_release);
        return true;
    }

    void release_color_buffer_handles(
        SharedColorBuffer& cb,
        std::atomic<uint32_t>& live_handles) noexcept {
        if (device != VK_NULL_HANDLE) {
            if (cb.vk_fb != VK_NULL_HANDLE && vk.vkDestroyFramebuffer != nullptr) {
                vk.vkDestroyFramebuffer(device, cb.vk_fb, nullptr);
                cb.vk_fb = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
            if (cb.vk_view != VK_NULL_HANDLE && vk.vkDestroyImageView != nullptr) {
                vk.vkDestroyImageView(device, cb.vk_view, nullptr);
                cb.vk_view = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
            if (cb.vk_image != VK_NULL_HANDLE && vk.vkDestroyImage != nullptr) {
                vk.vkDestroyImage(device, cb.vk_image, nullptr);
                cb.vk_image = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
            if (cb.vk_memory != VK_NULL_HANDLE && vk.vkFreeMemory != nullptr) {
                vk.vkFreeMemory(device, cb.vk_memory, nullptr);
                cb.vk_memory = VK_NULL_HANDLE;
                live_handles.fetch_sub(1u, std::memory_order_relaxed);
            }
        }
        cb.keyed_mutex.Reset();
        cb.d3d_srv.Reset();
        cb.d3d_texture.Reset();
    }
};

VulkanBackend::VulkanBackend() : impl_(std::make_unique<Impl>()) {}

VulkanBackend::~VulkanBackend() {
    shutdown();
}

void VulkanBackend::set_asg_device(qiv::devices::QivAsgDevice* asg_device) noexcept {
    asg_device_.store(asg_device, std::memory_order_release);
}

void VulkanBackend::set_sync_irq_callback(SyncIrqCallback cb) {
    std::lock_guard lock(sync_irq_cb_mutex_);
    sync_irq_cb_ = std::move(cb);
}

void VulkanBackend::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
        if (impl_->shut_down.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
    }

    // Abort and drain all active per-session resource tables BEFORE vkDeviceWaitIdle and
    // sync_thread->stop() so no VulkanAsgSession can submit new GPU work concurrently with
    // fence teardown (prevents VUID-vkDestroyFence-fence-01120 and command-buffer lifetime races).
    if (impl_->session_registry) {
        impl_->session_registry->destroy_all_active_tables();
    }

    // Wait for all remaining GPU work across both per-UID devices and system device BEFORE
    // releasing deferred retirements or stopping sync threads (zero VUID-vkDestroyFence-01120).
    if (impl_->device_pool) {
        impl_->device_pool->wait_all_idle();
    }
    if (impl_->device != VK_NULL_HANDLE && impl_->vk.vkDeviceWaitIdle != nullptr) {
        std::lock_guard q_lock(impl_->queue_mutex);
        VkResult result = impl_->vk.vkDeviceWaitIdle(impl_->device);
        while (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            result = impl_->vk.vkDeviceWaitIdle(impl_->device);
        }
    }

    if (impl_->sync_thread) {
        impl_->sync_thread->stop();
    }
    if (impl_->session_registry) {
        impl_->session_registry->release_after_device_idle();
    }
    if (impl_->device_pool) {
        impl_->device_pool->shutdown();
    }

    {
        std::lock_guard lock(impl_->cb_mutex);
        for (auto& [id, cb] : impl_->color_buffers) {
            impl_->release_color_buffer_handles(cb, live_vk_handles_);
        }
        impl_->color_buffers.clear();
    }

    if (impl_->device != VK_NULL_HANDLE) {
        if (impl_->pipeline_cache != VK_NULL_HANDLE) {
            {
                std::lock_guard pc_lock(impl_->pipeline_cache_mutex);
                (void)impl_->save_pipeline_cache_locked(pipeline_cache_bytes_);
            }
            if (impl_->vkDestroyPipelineCache != nullptr) {
                impl_->vkDestroyPipelineCache(impl_->device, impl_->pipeline_cache, nullptr);
            }
            impl_->pipeline_cache = VK_NULL_HANDLE;
        }
        if (impl_->cmd_pool != VK_NULL_HANDLE && impl_->vk.vkDestroyCommandPool != nullptr) {
            impl_->vk.vkDestroyCommandPool(impl_->device, impl_->cmd_pool, nullptr);
            impl_->cmd_pool = VK_NULL_HANDLE;
        }
        if (impl_->render_pass != VK_NULL_HANDLE && impl_->vk.vkDestroyRenderPass != nullptr) {
            impl_->vk.vkDestroyRenderPass(impl_->device, impl_->render_pass, nullptr);
            impl_->render_pass = VK_NULL_HANDLE;
        }
        if (impl_->vk.vkDestroyDevice != nullptr) {
            impl_->vk.vkDestroyDevice(impl_->device, nullptr);
        }
        impl_->device = VK_NULL_HANDLE;
    }

    if (impl_->instance != VK_NULL_HANDLE) {
        if (impl_->debug_messenger != VK_NULL_HANDLE &&
            impl_->vkDestroyDebugUtilsMessengerEXT != nullptr) {
            impl_->vkDestroyDebugUtilsMessengerEXT(impl_->instance, impl_->debug_messenger, nullptr);
            impl_->debug_messenger = VK_NULL_HANDLE;
        }
        if (impl_->vk.vkDestroyInstance != nullptr) {
            impl_->vk.vkDestroyInstance(impl_->instance, nullptr);
        }
        impl_->instance = VK_NULL_HANDLE;
    }

    transcoder_.reset();
    compute_context_.Reset();
    compute_device_.Reset();
    ui_device_.Reset();
}

std::expected<std::unique_ptr<VulkanBackend>, std::string> VulkanBackend::create(
    ID3D11Device* ui_device,
    LUID adapter_luid,
    FramePresenter* presenter,
    qiv::devices::QivAsgDevice* asg_device,
    const std::filesystem::path& shader_cache_dir,
    uint64_t shader_cache_max_bytes,
    std::shared_ptr<IBlobCacheStore> external_blob_cache) {
    if (ui_device == nullptr) {
        return std::unexpected("VulkanBackend::create: null ID3D11Device");
    }
    if (adapter_luid.LowPart == 0 && adapter_luid.HighPart == 0) {
        return std::unexpected("VulkanBackend::create: zero DXGI AdapterLuid");
    }

    HMODULE vk_mod = load_vulkan_dll();
    if (vk_mod == nullptr) {
        return std::unexpected("VulkanBackend::create: vulkan-1.dll not found");
    }

    auto backend = std::unique_ptr<VulkanBackend>(new VulkanBackend());
    backend->ui_device_ = ui_device;
    backend->presenter_ = presenter;
    backend->asg_device_.store(asg_device, std::memory_order_release);

    auto& vk = backend->impl_->vk;
    auto* raw_gipa = reinterpret_cast<void*>(GetProcAddress(vk_mod, "vkGetInstanceProcAddr"));
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(raw_gipa);
    if (vk.vkGetInstanceProcAddr == nullptr) {
        return std::unexpected("VulkanBackend::create: vkGetInstanceProcAddr missing");
    }

    vk.vkEnumerateInstanceVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vk.vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    vk.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        vk.vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
    if (vk.vkCreateInstance == nullptr) {
        return std::unexpected("VulkanBackend::create: vkCreateInstance missing");
    }

    uint32_t loader_ver = VK_API_VERSION_1_0;
    if (vk.vkEnumerateInstanceVersion != nullptr) {
        (void)vk.vkEnumerateInstanceVersion(&loader_ver);
    }
    if (loader_ver < VK_API_VERSION_1_1) {
        return std::unexpected("VulkanBackend::create: Vulkan loader < 1.1");
    }

    const uint32_t target_api = std::min(loader_ver, VK_API_VERSION_1_3);
    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "QivPlayer";
    app_info.applicationVersion = VK_MAKE_VERSION(0, 5, 0);
    app_info.pEngineName = "QivPlayer";
    app_info.engineVersion = VK_MAKE_VERSION(0, 5, 0);
    app_info.apiVersion = target_api;

    std::vector<const char*> instance_exts;
    VkDebugUtilsMessengerCreateInfoEXT debug_ci{};
    bool enable_debug_utils = false;
    if (has_instance_layers_env()) {
        auto enum_inst_exts = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            vk.vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceExtensionProperties"));
        if (enum_inst_exts != nullptr) {
            auto layer_exposes_debug_utils = [&](const char* layer_name) -> bool {
                uint32_t cnt = 0u;
                if (enum_inst_exts(layer_name, &cnt, nullptr) != VK_SUCCESS || cnt == 0u) {
                    return false;
                }
                std::vector<VkExtensionProperties> props(cnt);
                if (enum_inst_exts(layer_name, &cnt, props.data()) != VK_SUCCESS) {
                    return false;
                }
                return std::any_of(props.begin(), props.end(), [](const VkExtensionProperties& p) {
                    return std::strcmp(p.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0;
                });
            };
            if (layer_exposes_debug_utils(nullptr) ||
                layer_exposes_debug_utils("VK_LAYER_KHRONOS_validation")) {
                enable_debug_utils = true;
                instance_exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                debug_ci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
                debug_ci.messageSeverity =
                    VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                    VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
                debug_ci.messageType =
                    VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                    VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
                debug_ci.pfnUserCallback = &vulkan_debug_utils_callback;
                debug_ci.pUserData = &backend->validation_error_count_;
            }
        }
    }

    VkInstanceCreateInfo inst_ci{};
    inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_ci.pNext = enable_debug_utils ? &debug_ci : nullptr;
    inst_ci.pApplicationInfo = &app_info;
    inst_ci.enabledExtensionCount = static_cast<uint32_t>(instance_exts.size());
    inst_ci.ppEnabledExtensionNames = instance_exts.empty() ? nullptr : instance_exts.data();

    VkResult res = vk.vkCreateInstance(&inst_ci, nullptr, &backend->impl_->instance);
    if (res != VK_SUCCESS || backend->impl_->instance == VK_NULL_HANDLE) {
        return std::unexpected(format_vk_err("vkCreateInstance", res));
    }
    if (!vk.load_instance(backend->impl_->instance)) {
        return std::unexpected("VulkanBackend::create: failed loading Vulkan instance dispatch table");
    }
    if (enable_debug_utils) {
        auto create_messenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vk.vkGetInstanceProcAddr(backend->impl_->instance, "vkCreateDebugUtilsMessengerEXT"));
        backend->impl_->vkDestroyDebugUtilsMessengerEXT =
            reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                vk.vkGetInstanceProcAddr(backend->impl_->instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (create_messenger != nullptr && backend->impl_->vkDestroyDebugUtilsMessengerEXT != nullptr) {
            (void)create_messenger(
                backend->impl_->instance, &debug_ci, nullptr, &backend->impl_->debug_messenger);
        }
    }

    uint32_t phys_count = 0u;
    res = vk.vkEnumeratePhysicalDevices(backend->impl_->instance, &phys_count, nullptr);
    if (res != VK_SUCCESS || phys_count == 0u) {
        return std::unexpected("VulkanBackend::create: no Vulkan physical devices");
    }
    std::vector<VkPhysicalDevice> phys_devices(phys_count);
    res = vk.vkEnumeratePhysicalDevices(backend->impl_->instance, &phys_count, phys_devices.data());
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkEnumeratePhysicalDevices", res));
    }

    for (VkPhysicalDevice pd : phys_devices) {
        VkPhysicalDeviceIDProperties id_props{};
        id_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 props2{};
        props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props2.pNext = &id_props;
        vk.vkGetPhysicalDeviceProperties2(pd, &props2);
        if (id_props.deviceLUIDValid == VK_TRUE &&
            std::memcmp(id_props.deviceLUID, &adapter_luid, sizeof(LUID)) == 0) {
            backend->impl_->physical_device = pd;
            backend->impl_->phys_vendor_id = props2.properties.vendorID;
            backend->impl_->phys_device_id = props2.properties.deviceID;
            backend->impl_->phys_api_version = props2.properties.apiVersion;
            std::memcpy(
                backend->impl_->pipeline_cache_uuid.data(),
                props2.properties.pipelineCacheUUID,
                backend->impl_->pipeline_cache_uuid.size());
            backend->device_name_ = props2.properties.deviceName;
            backend->api_version_ =
                effective_vulkan_api_version(props2.properties.apiVersion, target_api);
            break;
        }
    }
    if (backend->impl_->physical_device == VK_NULL_HANDLE) {
        return std::unexpected("VulkanBackend::create: no Vulkan physical device matches DXGI AdapterLuid");
    }

    const VkPhysicalDevice phys_dev = backend->impl_->physical_device;
    const uint32_t effective_api =
        effective_vulkan_api_version(backend->impl_->phys_api_version, target_api);

    uint32_t ext_count = 0u;
    res = vk.vkEnumerateDeviceExtensionProperties(phys_dev, nullptr, &ext_count, nullptr);
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkEnumerateDeviceExtensionProperties", res));
    }
    std::vector<VkExtensionProperties> exts(ext_count);
    (void)vk.vkEnumerateDeviceExtensionProperties(phys_dev, nullptr, &ext_count, exts.data());
    auto has_ext = [&](const char* name) {
        return std::any_of(exts.begin(), exts.end(), [&](const VkExtensionProperties& e) {
            return std::strcmp(e.extensionName, name) == 0;
        });
    };
    if (!has_ext(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) ||
        !has_ext(VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME)) {
        return std::unexpected(
            "VulkanBackend::create: device lacks VK_KHR_external_memory_win32 or VK_KHR_win32_keyed_mutex");
    }

    uint32_t q_count = 0u;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(phys_dev, &q_count, nullptr);
    std::vector<VkQueueFamilyProperties> q_props(q_count);
    vk.vkGetPhysicalDeviceQueueFamilyProperties(phys_dev, &q_count, q_props.data());
    for (uint32_t i = 0u; i < q_count; ++i) {
        if ((q_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0u) {
            backend->impl_->graphics_queue_family = i;
            break;
        }
    }
    if (backend->impl_->graphics_queue_family == UINT32_MAX) {
        return std::unexpected("VulkanBackend::create: no graphics queue family");
    }

    // Query physical device properties + Vulkan 1.1/1.2/1.3 limits.
    VkPhysicalDeviceProperties2 full_props2{};
    full_props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    VkPhysicalDeviceVulkan11Properties props_11{};
    props_11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
    VkPhysicalDeviceVulkan12Properties props_12{};
    props_12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
    VkPhysicalDeviceVulkan13Properties props_13{};
    props_13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
    VkPhysicalDeviceSubgroupProperties props_subgroup{};
    props_subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    VkPhysicalDeviceDepthStencilResolveProperties props_dsr{};
    props_dsr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES;
    VkPhysicalDeviceInlineUniformBlockProperties props_iub{};
    props_iub.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES;

    void** props_tail = &full_props2.pNext;
    if (effective_api >= VK_API_VERSION_1_2) {
        chain_pnext(props_tail, &props_11, &props_11.pNext);
        chain_pnext(props_tail, &props_12, &props_12.pNext);
    } else {
        chain_pnext(props_tail, &props_subgroup, &props_subgroup.pNext);
        if (has_ext(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME)) {
            chain_pnext(props_tail, &props_dsr, &props_dsr.pNext);
        }
    }
    if (effective_api >= VK_API_VERSION_1_3) {
        chain_pnext(props_tail, &props_13, &props_13.pNext);
    } else if (has_ext(VK_EXT_INLINE_UNIFORM_BLOCK_EXTENSION_NAME)) {
        chain_pnext(props_tail, &props_iub, &props_iub.pNext);
    }
    vk.vkGetPhysicalDeviceProperties2(phys_dev, &full_props2);

    // Query supported physical device features across Vulkan 1.0/1.1/1.2/1.3 + EXT dynamic state.
    VkPhysicalDeviceFeatures2 sup_f2{};
    sup_f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    VkPhysicalDeviceVulkan11Features sup_11{};
    sup_11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    VkPhysicalDeviceVulkan12Features sup_12{};
    sup_12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan13Features sup_13{};
    sup_13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT sup_eds{};
    sup_eds.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT sup_eds2{};
    sup_eds2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT;

    VkPhysicalDevice16BitStorageFeatures sup_16bit{};
    sup_16bit.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
    VkPhysicalDeviceMultiviewFeatures sup_mv{};
    sup_mv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
    VkPhysicalDeviceShaderDrawParametersFeatures sup_sdp{};
    sup_sdp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
    VkPhysicalDeviceTimelineSemaphoreFeatures sup_tl{};
    sup_tl.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    VkPhysicalDeviceShaderFloat16Int8Features sup_f16i8{};
    sup_f16i8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
    VkPhysicalDeviceImagelessFramebufferFeatures sup_imfb{};
    sup_imfb.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES;
    VkPhysicalDeviceHostQueryResetFeatures sup_hqr{};
    sup_hqr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES;
    VkPhysicalDeviceSynchronization2Features sup_sync2{};
    sup_sync2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
    VkPhysicalDeviceDynamicRenderingFeatures sup_dynren{};
    sup_dynren.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    VkPhysicalDeviceInlineUniformBlockFeatures sup_iub{};
    sup_iub.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES;
    VkPhysicalDeviceMaintenance4Features sup_m4{};
    sup_m4.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES;

    void** feat_tail = &sup_f2.pNext;
    if (effective_api >= VK_API_VERSION_1_2) {
        chain_pnext(feat_tail, &sup_11, &sup_11.pNext);
        chain_pnext(feat_tail, &sup_12, &sup_12.pNext);
    } else {
        chain_pnext(feat_tail, &sup_16bit, &sup_16bit.pNext);
        chain_pnext(feat_tail, &sup_mv, &sup_mv.pNext);
        chain_pnext(feat_tail, &sup_sdp, &sup_sdp.pNext);
        if (has_ext(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_tl, &sup_tl.pNext);
        }
        if (has_ext(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_f16i8, &sup_f16i8.pNext);
        }
        if (has_ext(VK_KHR_IMAGELESS_FRAMEBUFFER_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_imfb, &sup_imfb.pNext);
        }
        if (has_ext(VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_hqr, &sup_hqr.pNext);
        }
    }
    if (effective_api >= VK_API_VERSION_1_3) {
        chain_pnext(feat_tail, &sup_13, &sup_13.pNext);
    } else {
        if (has_ext(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_sync2, &sup_sync2.pNext);
        }
        if (has_ext(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_dynren, &sup_dynren.pNext);
        }
        if (has_ext(VK_EXT_INLINE_UNIFORM_BLOCK_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_iub, &sup_iub.pNext);
        }
        if (has_ext(VK_KHR_MAINTENANCE_4_EXTENSION_NAME)) {
            chain_pnext(feat_tail, &sup_m4, &sup_m4.pNext);
        }
    }
    if (has_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
        chain_pnext(feat_tail, &sup_eds, &sup_eds.pNext);
    }
    if (has_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME)) {
        chain_pnext(feat_tail, &sup_eds2, &sup_eds2.pNext);
    }
    vk.vkGetPhysicalDeviceFeatures2(phys_dev, &sup_f2);

    if (effective_api < VK_API_VERSION_1_2) {
        sup_11.storageBuffer16BitAccess = sup_16bit.storageBuffer16BitAccess;
        sup_11.uniformAndStorageBuffer16BitAccess = sup_16bit.uniformAndStorageBuffer16BitAccess;
        sup_11.storagePushConstant16 = sup_16bit.storagePushConstant16;
        sup_11.storageInputOutput16 = sup_16bit.storageInputOutput16;
        sup_11.multiview = sup_mv.multiview;
        sup_11.shaderDrawParameters = sup_sdp.shaderDrawParameters;
        sup_12.timelineSemaphore = sup_tl.timelineSemaphore;
        sup_12.shaderFloat16 = sup_f16i8.shaderFloat16;
        sup_12.shaderInt8 = sup_f16i8.shaderInt8;
        sup_12.imagelessFramebuffer = sup_imfb.imagelessFramebuffer;
        sup_12.hostQueryReset = sup_hqr.hostQueryReset;
    }
    if (effective_api < VK_API_VERSION_1_3) {
        sup_13.synchronization2 = sup_sync2.synchronization2;
        sup_13.dynamicRendering = sup_dynren.dynamicRendering;
        sup_13.inlineUniformBlock = sup_iub.inlineUniformBlock;
        sup_13.descriptorBindingInlineUniformBlockUpdateAfterBind = VK_FALSE;
        sup_13.maintenance4 = sup_m4.maintenance4;
    }

    // Build filtered enabled feature chain containing strictly our backed feature subset.
    VkPhysicalDeviceFeatures2 enabled_f2{};
    enabled_f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    enabled_f2.features = filter_backed_vk10_features(sup_f2.features, full_props2.properties.limits);
    VkPhysicalDeviceVulkan11Features enabled_11 = filter_backed_vk11_features(sup_11);
    VkPhysicalDeviceVulkan12Features enabled_12 = filter_backed_vk12_features(sup_12);
    VkPhysicalDeviceVulkan13Features enabled_13 = filter_backed_vk13_features(sup_13);
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT enabled_eds = sup_eds;
    enabled_eds.pNext = nullptr;
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT enabled_eds2 = sup_eds2;
    enabled_eds2.pNext = nullptr;

    VkPhysicalDevice16BitStorageFeatures en_16bit = sup_16bit;
    en_16bit.pNext = nullptr;
    VkPhysicalDeviceMultiviewFeatures en_mv = sup_mv;
    en_mv.pNext = nullptr;
    en_mv.multiviewGeometryShader = VK_FALSE;
    en_mv.multiviewTessellationShader = VK_FALSE;
    VkPhysicalDeviceShaderDrawParametersFeatures en_sdp = sup_sdp;
    en_sdp.pNext = nullptr;
    VkPhysicalDeviceTimelineSemaphoreFeatures en_tl = sup_tl;
    en_tl.pNext = nullptr;
    VkPhysicalDeviceShaderFloat16Int8Features en_f16i8 = sup_f16i8;
    en_f16i8.pNext = nullptr;
    VkPhysicalDeviceImagelessFramebufferFeatures en_imfb = sup_imfb;
    en_imfb.pNext = nullptr;
    VkPhysicalDeviceHostQueryResetFeatures en_hqr = sup_hqr;
    en_hqr.pNext = nullptr;
    VkPhysicalDeviceSynchronization2Features en_sync2 = sup_sync2;
    en_sync2.pNext = nullptr;
    VkPhysicalDeviceDynamicRenderingFeatures en_dynren = sup_dynren;
    en_dynren.pNext = nullptr;
    VkPhysicalDeviceInlineUniformBlockFeatures en_iub = sup_iub;
    en_iub.pNext = nullptr;
    en_iub.descriptorBindingInlineUniformBlockUpdateAfterBind = VK_FALSE;
    VkPhysicalDeviceMaintenance4Features en_m4 = sup_m4;
    en_m4.pNext = nullptr;

    std::vector<const char*> enabled_exts = {
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_WIN32_KEYED_MUTEX_EXTENSION_NAME,
    };
    const char* optional_exts[] = {
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
        VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
        VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
        VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
        VK_KHR_SEPARATE_DEPTH_STENCIL_LAYOUTS_EXTENSION_NAME,
        VK_KHR_MULTIVIEW_EXTENSION_NAME,
        VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME,
        VK_KHR_DESCRIPTOR_UPDATE_TEMPLATE_EXTENSION_NAME,
        VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
        VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
        VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
        VK_KHR_IMAGELESS_FRAMEBUFFER_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_1_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_2_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_3_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_4_EXTENSION_NAME,
        VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME,
        VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME,
        VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
        VK_EXT_INLINE_UNIFORM_BLOCK_EXTENSION_NAME,
        VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME,
        VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME,
    };
    for (const char* ext_name : optional_exts) {
        if (has_ext(ext_name)) {
            enabled_exts.push_back(ext_name);
        }
    }
    auto is_ext_enabled = [&](const char* name) {
        return std::any_of(enabled_exts.begin(), enabled_exts.end(), [&](const char* enabled) {
            return std::strcmp(enabled, name) == 0;
        });
    };

    void** en_tail = &enabled_f2.pNext;
    if (effective_api >= VK_API_VERSION_1_2) {
        chain_pnext(en_tail, &enabled_11, &enabled_11.pNext);
        chain_pnext(en_tail, &enabled_12, &enabled_12.pNext);
    } else {
        chain_pnext(en_tail, &en_16bit, &en_16bit.pNext);
        chain_pnext(en_tail, &en_mv, &en_mv.pNext);
        chain_pnext(en_tail, &en_sdp, &en_sdp.pNext);
        if (is_ext_enabled(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_tl, &en_tl.pNext);
        }
        if (is_ext_enabled(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_f16i8, &en_f16i8.pNext);
        }
        if (is_ext_enabled(VK_KHR_IMAGELESS_FRAMEBUFFER_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_imfb, &en_imfb.pNext);
        }
        if (is_ext_enabled(VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_hqr, &en_hqr.pNext);
        }
    }
    if (effective_api >= VK_API_VERSION_1_3) {
        chain_pnext(en_tail, &enabled_13, &enabled_13.pNext);
    } else {
        if (is_ext_enabled(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_sync2, &en_sync2.pNext);
        }
        if (is_ext_enabled(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_dynren, &en_dynren.pNext);
        }
        if (is_ext_enabled(VK_EXT_INLINE_UNIFORM_BLOCK_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_iub, &en_iub.pNext);
        }
        if (is_ext_enabled(VK_KHR_MAINTENANCE_4_EXTENSION_NAME)) {
            chain_pnext(en_tail, &en_m4, &en_m4.pNext);
        }
    }
    if (is_ext_enabled(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) &&
        enabled_eds.extendedDynamicState == VK_TRUE) {
        chain_pnext(en_tail, &enabled_eds, &enabled_eds.pNext);
    }
    if (is_ext_enabled(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME) &&
        enabled_eds2.extendedDynamicState2 == VK_TRUE) {
        chain_pnext(en_tail, &enabled_eds2, &enabled_eds2.pNext);
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo q_ci{};
    q_ci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    q_ci.queueFamilyIndex = backend->impl_->graphics_queue_family;
    q_ci.queueCount = 1u;
    q_ci.pQueuePriorities = &priority;

    VkDeviceCreateInfo dev_ci{};
    dev_ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dev_ci.pNext = &enabled_f2;
    dev_ci.queueCreateInfoCount = 1u;
    dev_ci.pQueueCreateInfos = &q_ci;
    dev_ci.enabledExtensionCount = static_cast<uint32_t>(enabled_exts.size());
    dev_ci.ppEnabledExtensionNames = enabled_exts.data();
    dev_ci.pEnabledFeatures = nullptr;

    res = vk.vkCreateDevice(phys_dev, &dev_ci, nullptr, &backend->impl_->device);
    if (res != VK_SUCCESS || backend->impl_->device == VK_NULL_HANDLE) {
        return std::unexpected(format_vk_err("vkCreateDevice", res));
    }
    if (!vk.load_device(backend->impl_->device)) {
        return std::unexpected("VulkanBackend::create: failed loading Vulkan device dispatch table");
    }

    // Resolve vkGetBufferDeviceAddress (core 1.2 or KHR).
    backend->impl_->vkGetBufferDeviceAddress = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
        vk.vkGetDeviceProcAddr(backend->impl_->device, "vkGetBufferDeviceAddress"));
    if (backend->impl_->vkGetBufferDeviceAddress == nullptr) {
        backend->impl_->vkGetBufferDeviceAddress = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
            vk.vkGetDeviceProcAddr(backend->impl_->device, "vkGetBufferDeviceAddressKHR"));
    }

    // Save validated device creation template for isolated per-UID VkDevicePool instances.
    {
        auto& tpl = backend->impl_->device_template;
        tpl.effective_api = effective_api;
        tpl.enabled_f2 = enabled_f2;
        tpl.enabled_f2.pNext = nullptr;
        tpl.enabled_11 = enabled_11;
        tpl.enabled_11.pNext = nullptr;
        tpl.enabled_12 = enabled_12;
        tpl.enabled_12.pNext = nullptr;
        tpl.enabled_13 = enabled_13;
        tpl.enabled_13.pNext = nullptr;
        tpl.enabled_eds = enabled_eds;
        tpl.enabled_eds.pNext = nullptr;
        tpl.enabled_eds2 = enabled_eds2;
        tpl.enabled_eds2.pNext = nullptr;
        tpl.en_16bit = en_16bit;
        tpl.en_mv = en_mv;
        tpl.en_sdp = en_sdp;
        tpl.en_tl = en_tl;
        tpl.en_f16i8 = en_f16i8;
        tpl.en_imfb = en_imfb;
        tpl.en_hqr = en_hqr;
        tpl.en_sync2 = en_sync2;
        tpl.en_dynren = en_dynren;
        tpl.en_iub = en_iub;
        tpl.en_m4 = en_m4;
        tpl.enabled_ext_names.clear();
        for (const char* e : enabled_exts) {
            tpl.enabled_ext_names.emplace_back(e);
        }
    }

    backend->impl_->shader_cache_dir = shader_cache_dir;
    backend->impl_->external_blob_cache = std::move(external_blob_cache);
    const uint64_t clamped_cache_cap =
        (shader_cache_max_bytes > 0ULL)
            ? std::clamp<uint64_t>(shader_cache_max_bytes, 16ULL * 1024ULL * 1024ULL, 512ULL * 1024ULL * 1024ULL)
            : (64ULL * 1024ULL * 1024ULL);
    backend->impl_->shader_cache_max_bytes = static_cast<size_t>(clamped_cache_cap);
    backend->impl_->vkCreatePipelineCache = reinterpret_cast<PFN_vkCreatePipelineCache>(
        vk.vkGetDeviceProcAddr(backend->impl_->device, "vkCreatePipelineCache"));
    backend->impl_->vkGetPipelineCacheData = reinterpret_cast<PFN_vkGetPipelineCacheData>(
        vk.vkGetDeviceProcAddr(backend->impl_->device, "vkGetPipelineCacheData"));
    backend->impl_->vkDestroyPipelineCache = reinterpret_cast<PFN_vkDestroyPipelineCache>(
        vk.vkGetDeviceProcAddr(backend->impl_->device, "vkDestroyPipelineCache"));
    if (backend->impl_->vkCreatePipelineCache != nullptr) {
        std::vector<uint8_t> initial_cache;
        bool valid_initial = false;
        if (backend->impl_->external_blob_cache != nullptr || !shader_cache_dir.empty()) {
            auto candidate = (backend->impl_->external_blob_cache != nullptr)
                                 ? backend->impl_->external_blob_cache->load_named_blob(
                                       "vk_pipeline_cache.bin", backend->impl_->shader_cache_max_bytes)
                                 : read_file_bounded(
                                       shader_cache_dir / "vk_pipeline_cache.bin",
                                       backend->impl_->shader_cache_max_bytes);
            if (validate_vk_pipeline_cache_header(
                    candidate,
                    backend->impl_->phys_vendor_id,
                    backend->impl_->phys_device_id,
                    backend->impl_->pipeline_cache_uuid)) {
                initial_cache = std::move(candidate);
                valid_initial = true;
            }
        }
        VkPipelineCacheCreateInfo pc_ci{};
        pc_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        if (valid_initial && !initial_cache.empty()) {
            pc_ci.initialDataSize = initial_cache.size();
            pc_ci.pInitialData = initial_cache.data();
        }
        VkPipelineCache pc = VK_NULL_HANDLE;
        if (backend->impl_->vkCreatePipelineCache(backend->impl_->device, &pc_ci, nullptr, &pc) == VK_SUCCESS &&
            pc != VK_NULL_HANDLE) {
            backend->impl_->pipeline_cache = pc;
            if (valid_initial) {
                backend->pipeline_cache_loaded_.store(true, std::memory_order_release);
                backend->pipeline_cache_bytes_.store(initial_cache.size(), std::memory_order_release);
            }
        }
    }

    vk.vkGetDeviceQueue(backend->impl_->device, backend->impl_->graphics_queue_family, 0u, &backend->impl_->queue);

    // Reusable render pass strictly transitioning VK_IMAGE_LAYOUT_GENERAL -> COLOR_ATTACHMENT -> GENERAL (Pitfall #7).
    VkAttachmentDescription color_att{};
    color_att.format = VK_FORMAT_R8G8B8A8_UNORM;
    color_att.samples = VK_SAMPLE_COUNT_1_BIT;
    color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color_att.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
    color_att.finalLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkAttachmentReference color_ref{};
    color_ref.attachment = 0u;
    color_ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1u;
    subpass.pColorAttachments = &color_ref;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0u;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0u;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rp_ci{};
    rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_ci.attachmentCount = 1u;
    rp_ci.pAttachments = &color_att;
    rp_ci.subpassCount = 1u;
    rp_ci.pSubpasses = &subpass;
    rp_ci.dependencyCount = 1u;
    rp_ci.pDependencies = &dep;

    res = vk.vkCreateRenderPass(backend->impl_->device, &rp_ci, nullptr, &backend->impl_->render_pass);
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkCreateRenderPass", res));
    }

    VkCommandPoolCreateInfo pool_ci{};
    pool_ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_ci.queueFamilyIndex = backend->impl_->graphics_queue_family;
    pool_ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    res = vk.vkCreateCommandPool(backend->impl_->device, &pool_ci, nullptr, &backend->impl_->cmd_pool);
    if (res != VK_SUCCESS) {
        return std::unexpected(format_vk_err("vkCreateCommandPool", res));
    }

    // Start dedicated VulkanSyncThread (zero vkQueueWaitIdle).
    VulkanBackend* raw = backend.get();
    backend->impl_->sync_thread = std::make_unique<VulkanSyncThread>(
        /*wait_hook=*/[raw](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
            const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
            return static_cast<int32_t>(raw->impl_->vk.vkWaitForFences(
                raw->impl_->device, 1u, &fence, VK_TRUE, timeout_ns));
        },
        /*destroy_hook=*/[raw](uint64_t fence_raw) {
            const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
            if (fence != VK_NULL_HANDLE && raw->impl_->vk.vkDestroyFence != nullptr) {
                raw->impl_->vk.vkDestroyFence(raw->impl_->device, fence, nullptr);
                raw->live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
            }
        },
        /*signal_irq_fn=*/[raw](uint64_t sync_id) {
            if (auto* asg = raw->asg_device_.load(std::memory_order_acquire)) {
                asg->signal_sync_irq(sync_id);
            }
            SyncIrqCallback cb;
            {
                std::lock_guard lock(raw->sync_irq_cb_mutex_);
                cb = raw->sync_irq_cb_;
            }
            if (cb) {
                cb(sync_id);
            }
        });

    // Optional dedicated compute D3D11 device on the same adapter for ASTC/ETC2 -> BC1/BC3/BC7.
    Microsoft::WRL::ComPtr<IDXGIDevice> ui_dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> ui_adapter;
    if (SUCCEEDED(ui_device->QueryInterface(IID_PPV_ARGS(&ui_dxgi))) &&
        SUCCEEDED(ui_dxgi->GetAdapter(&ui_adapter))) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(D3D11CreateDevice(
                ui_adapter.Get(),
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                0u,
                levels,
                static_cast<UINT>(std::size(levels)),
                D3D11_SDK_VERSION,
                &backend->compute_device_,
                &obtained,
                &backend->compute_context_)) &&
            backend->compute_device_ != nullptr) {
            if (auto tc = TextureTranscoder::create(backend->compute_device_.Get()); tc.has_value()) {
                backend->transcoder_ = std::move(*tc);
            }
        }
    }

    // Populate host memory mapping & honest capability snapshot for guest ICDs.
    vk.vkGetPhysicalDeviceMemoryProperties(phys_dev, &backend->impl_->memory_properties);
    const auto& mem_props = backend->impl_->memory_properties;

    uint32_t probe_buf_bits = 0xFFFFFFFFu;
    uint32_t probe_img_bits = 0xFFFFFFFFu;
    {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = 256u;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer probe_buf = VK_NULL_HANDLE;
        if (vk.vkCreateBuffer(backend->impl_->device, &bci, nullptr, &probe_buf) == VK_SUCCESS &&
            probe_buf != VK_NULL_HANDLE) {
            VkMemoryRequirements breqs{};
            vk.vkGetBufferMemoryRequirements(backend->impl_->device, probe_buf, &breqs);
            probe_buf_bits = breqs.memoryTypeBits;
            vk.vkDestroyBuffer(backend->impl_->device, probe_buf, nullptr);
        }

        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {64u, 64u, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage probe_img = VK_NULL_HANDLE;
        if (vk.vkCreateImage(backend->impl_->device, &ici, nullptr, &probe_img) == VK_SUCCESS &&
            probe_img != VK_NULL_HANDLE) {
            VkMemoryRequirements ireqs{};
            vk.vkGetImageMemoryRequirements(backend->impl_->device, probe_img, &ireqs);
            probe_img_bits = ireqs.memoryTypeBits;
            vk.vkDestroyImage(backend->impl_->device, probe_img, nullptr);
        }
    }

    uint64_t best_dev_heap_bytes = 0ULL;
    uint32_t best_dev_score = 0u;
    uint32_t best_host_score = 0u;
    uint64_t dev_local_heap_bytes = 0ULL;
    uint64_t host_vis_heap_bytes = 0ULL;

    for (uint32_t h = 0u; h < mem_props.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; ++h) {
        if ((mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0u) {
            dev_local_heap_bytes = std::max(dev_local_heap_bytes, mem_props.memoryHeaps[h].size);
        }
    }
    for (uint32_t i = 0u; i < mem_props.memoryTypeCount && i < 32u; ++i) {
        const VkMemoryPropertyFlags pf = mem_props.memoryTypes[i].propertyFlags;
        const uint32_t heap_idx = mem_props.memoryTypes[i].heapIndex;
        const uint64_t heap_sz =
            (heap_idx < mem_props.memoryHeapCount) ? mem_props.memoryHeaps[heap_idx].size : 0ULL;
        const uint32_t bit = 1u << i;

        if ((pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u) {
            backend->impl_->device_local_type_mask |= bit;
            uint32_t score = 1u;
            if ((pf & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0u) {
                score += 4u; // Prefer pure VRAM over small BAR aperture on discrete GPUs
            }
            if ((probe_buf_bits & bit) != 0u) {
                score += 2u;
            }
            if ((probe_img_bits & bit) != 0u) {
                score += 2u;
            }
            if (score > best_dev_score || (score == best_dev_score && heap_sz > best_dev_heap_bytes)) {
                best_dev_score = score;
                best_dev_heap_bytes = heap_sz;
                backend->impl_->device_local_type_index = i;
            }
        }
        if ((pf & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            backend->impl_->host_coherent_type_mask |= bit;
            if ((pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0u || host_vis_heap_bytes == 0ULL) {
                host_vis_heap_bytes = std::max(host_vis_heap_bytes, heap_sz);
            }
            uint32_t score = 1u;
            if ((pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0u) {
                score += 4u; // Prefer system RAM heap for staging/mapped allocations
            }
            if ((pf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0u) {
                score += 2u; // Faster host download reads
            }
            if (score > best_host_score) {
                best_host_score = score;
                backend->impl_->host_coherent_type_index = i;
            }
        }
    }
    if (backend->impl_->host_coherent_type_mask == 0u) {
        for (uint32_t i = 0u; i < mem_props.memoryTypeCount && i < 32u; ++i) {
            if ((mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0u) {
                backend->impl_->host_coherent_type_mask |= (1u << i);
                if (backend->impl_->host_coherent_type_index == UINT32_MAX) {
                    backend->impl_->host_coherent_type_index = i;
                    const uint32_t h = mem_props.memoryTypes[i].heapIndex;
                    if (h < mem_props.memoryHeapCount) {
                        host_vis_heap_bytes = std::max(host_vis_heap_bytes, mem_props.memoryHeaps[h].size);
                    }
                }
            }
        }
    }

    const bool has_timeline_fns =
        (vk.vkGetSemaphoreCounterValue != nullptr || vk.vkGetSemaphoreCounterValueKHR != nullptr) &&
        (vk.vkWaitSemaphores != nullptr || vk.vkWaitSemaphoresKHR != nullptr) &&
        (vk.vkSignalSemaphore != nullptr || vk.vkSignalSemaphoreKHR != nullptr);
    const bool has_sync2_fns =
        (vk.vkCmdPipelineBarrier2 != nullptr || vk.vkCmdPipelineBarrier2KHR != nullptr) &&
        (vk.vkQueueSubmit2 != nullptr || vk.vkQueueSubmit2KHR != nullptr);
    const bool has_dyn_render_fns =
        (vk.vkCmdBeginRendering != nullptr || vk.vkCmdBeginRenderingKHR != nullptr) &&
        (vk.vkCmdEndRendering != nullptr || vk.vkCmdEndRenderingKHR != nullptr);
    const bool has_rp2_fns =
        (vk.vkCreateRenderPass2 != nullptr || vk.vkCreateRenderPass2KHR != nullptr);
    const bool has_copy2_fns =
        (vk.vkCmdCopyBuffer2 != nullptr || vk.vkCmdCopyBuffer2KHR != nullptr) &&
        (vk.vkCmdCopyBufferToImage2 != nullptr || vk.vkCmdCopyBufferToImage2KHR != nullptr) &&
        (vk.vkCmdCopyImage2 != nullptr || vk.vkCmdCopyImage2KHR != nullptr) &&
        (vk.vkCmdCopyImageToBuffer2 != nullptr || vk.vkCmdCopyImageToBuffer2KHR != nullptr);
    const bool has_dut_fns =
        (vk.vkCreateDescriptorUpdateTemplate != nullptr || vk.vkCreateDescriptorUpdateTemplateKHR != nullptr) &&
        (vk.vkDestroyDescriptorUpdateTemplate != nullptr || vk.vkDestroyDescriptorUpdateTemplateKHR != nullptr) &&
        (vk.vkUpdateDescriptorSetWithTemplate != nullptr || vk.vkUpdateDescriptorSetWithTemplateKHR != nullptr);
    const bool has_bm2_fns =
        (vk.vkBindBufferMemory2 != nullptr || vk.vkBindBufferMemory2KHR != nullptr) &&
        (vk.vkBindImageMemory2 != nullptr || vk.vkBindImageMemory2KHR != nullptr);
    const bool has_gmr2_fns =
        (vk.vkGetBufferMemoryRequirements2 != nullptr || vk.vkGetBufferMemoryRequirements2KHR != nullptr) &&
        (vk.vkGetImageMemoryRequirements2 != nullptr || vk.vkGetImageMemoryRequirements2KHR != nullptr);
    const bool has_draw_ind_count_fns =
        (vk.vkCmdDrawIndirectCount != nullptr || vk.vkCmdDrawIndirectCountKHR != nullptr) &&
        (vk.vkCmdDrawIndexedIndirectCount != nullptr || vk.vkCmdDrawIndexedIndirectCountKHR != nullptr);
    const bool has_eds_fns =
        (vk.vkCmdSetCullMode != nullptr || vk.vkCmdSetCullModeEXT != nullptr) &&
        (vk.vkCmdSetFrontFace != nullptr || vk.vkCmdSetFrontFaceEXT != nullptr) &&
        (vk.vkCmdSetPrimitiveTopology != nullptr || vk.vkCmdSetPrimitiveTopologyEXT != nullptr) &&
        (vk.vkCmdSetViewportWithCount != nullptr || vk.vkCmdSetViewportWithCountEXT != nullptr) &&
        (vk.vkCmdSetScissorWithCount != nullptr || vk.vkCmdSetScissorWithCountEXT != nullptr);
    const bool has_eds2_fns =
        (vk.vkCmdSetRasterizerDiscardEnable != nullptr || vk.vkCmdSetRasterizerDiscardEnableEXT != nullptr) &&
        (vk.vkCmdSetDepthBiasEnable != nullptr || vk.vkCmdSetDepthBiasEnableEXT != nullptr) &&
        (vk.vkCmdSetPrimitiveRestartEnable != nullptr || vk.vkCmdSetPrimitiveRestartEnableEXT != nullptr);

    backend->impl_->host_native_etc2 = (enabled_f2.features.textureCompressionETC2 == VK_TRUE);
    backend->impl_->host_native_astc_ldr = (enabled_f2.features.textureCompressionASTC_LDR == VK_TRUE);
    backend->impl_->timeline_semaphore_enabled =
        (enabled_12.timelineSemaphore == VK_TRUE) && has_timeline_fns;
    backend->impl_->dynamic_rendering_enabled =
        (enabled_13.dynamicRendering == VK_TRUE) && has_dyn_render_fns;
    backend->impl_->imageless_framebuffer_enabled =
        (enabled_12.imagelessFramebuffer == VK_TRUE);
    backend->impl_->inline_uniform_block_enabled =
        (enabled_13.inlineUniformBlock == VK_TRUE);
    backend->impl_->extended_dynamic_state_enabled =
        ((enabled_eds.extendedDynamicState == VK_TRUE) || effective_api >= VK_API_VERSION_1_3) &&
        has_eds_fns;
    backend->impl_->extended_dynamic_state2_enabled =
        ((enabled_eds2.extendedDynamicState2 == VK_TRUE) || effective_api >= VK_API_VERSION_1_3) &&
        has_eds2_fns;
    backend->impl_->bda_enabled =
        (enabled_12.bufferDeviceAddress == VK_TRUE) &&
        (backend->impl_->vkGetBufferDeviceAddress != nullptr);
    backend->impl_->subgroup_size_control_enabled =
        (enabled_13.subgroupSizeControl == VK_TRUE);
    backend->impl_->compute_full_subgroups_enabled =
        (enabled_13.computeFullSubgroups == VK_TRUE);

    if (!backend->impl_->bda_enabled) {
        enabled_12.bufferDeviceAddress = VK_FALSE;
    }

    if (!backend->impl_->timeline_semaphore_enabled) {
        enabled_12.timelineSemaphore = VK_FALSE;
    }
    if (!backend->impl_->dynamic_rendering_enabled) {
        enabled_13.dynamicRendering = VK_FALSE;
    }
    if (!(enabled_13.synchronization2 == VK_TRUE && has_sync2_fns)) {
        enabled_13.synchronization2 = VK_FALSE;
    }
    if (!(enabled_12.drawIndirectCount == VK_TRUE && has_draw_ind_count_fns)) {
        enabled_12.drawIndirectCount = VK_FALSE;
    }
    if (!(enabled_12.hostQueryReset == VK_TRUE && vk.vkResetQueryPool != nullptr)) {
        enabled_12.hostQueryReset = VK_FALSE;
    }
    if (!(enabled_12.separateDepthStencilLayouts == VK_TRUE && has_rp2_fns)) {
        enabled_12.separateDepthStencilLayouts = VK_FALSE;
    }

    const auto& lim = full_props2.properties.limits;
    backend->impl_->device_limits = lim;
    backend->impl_->has_device_limits = true;
    backend->impl_->non_coherent_atom_size = std::max<uint64_t>(1ULL, lim.nonCoherentAtomSize);
    backend->impl_->max_buffer_size = 1ULL << 30;
    if (vk.vkGetPhysicalDeviceProperties2 != nullptr && effective_api >= VK_API_VERSION_1_3) {
        VkPhysicalDeviceMaintenance4Properties m4_props{};
        m4_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &m4_props;
        vk.vkGetPhysicalDeviceProperties2(phys_dev, &p2);
        if (m4_props.maxBufferSize > 0ULL) {
            backend->impl_->max_buffer_size = std::min<uint64_t>(backend->impl_->max_buffer_size, m4_props.maxBufferSize);
        }
    }

    QivVkHostCapsPayload caps{};
    caps.struct_version = kQivVkHostCapsVersion;
    caps.wire_protocol_version = QIV_VK_WIRE_PROTOCOL_VERSION;
    caps.opcode_table_hash = QIV_VK_OPCODE_TABLE_HASH;
    if (effective_api >= VK_API_VERSION_1_2) {
        caps.caps_reserved0 = encode_ds_resolve_caps(
            static_cast<uint32_t>(props_12.supportedDepthResolveModes),
            static_cast<uint32_t>(props_12.supportedStencilResolveModes),
            props_12.independentResolveNone == VK_TRUE,
            props_12.independentResolve == VK_TRUE);
    } else if (has_ext(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME)) {
        caps.caps_reserved0 = encode_ds_resolve_caps(
            static_cast<uint32_t>(props_dsr.supportedDepthResolveModes),
            static_cast<uint32_t>(props_dsr.supportedStencilResolveModes),
            props_dsr.independentResolveNone == VK_TRUE,
            props_dsr.independentResolve == VK_TRUE);
    } else {
        caps.caps_reserved0 = 0u;
    }
    caps.driver_version = full_props2.properties.driverVersion;
    caps.vendor_id = full_props2.properties.vendorID;
    caps.device_id = full_props2.properties.deviceID;
    caps.device_type = static_cast<uint32_t>(full_props2.properties.deviceType);
    caps.feature_bits = encode_vk10_feature_bits(enabled_f2.features);
    caps.vk11_feature_bits = encode_vk11_feature_bits(enabled_11);
    caps.vk12_feature_bits = encode_vk12_feature_bits(enabled_12);
    caps.vk13_feature_bits = encode_vk13_feature_bits(enabled_13);

    const GuestVkBacking guest_backing{
        .v11 = caps.vk11_feature_bits,
        .v12 = caps.vk12_feature_bits,
        .v13 = caps.vk13_feature_bits,
        .buffer_device_address = backend->impl_->bda_enabled,
    };
    const uint32_t honest_guest_api = highest_fully_backed_api(effective_api, guest_backing);
    caps.api_version = honest_guest_api;
    backend->api_version_ = honest_guest_api;

    uint64_t ext_bits = 0ULL;
    if (backend->impl_->timeline_semaphore_enabled) {
        ext_bits |= kVkExtTimelineSemaphore;
    }
    if (enabled_13.synchronization2 == VK_TRUE) {
        ext_bits |= kVkExtSynchronization2;
    }
    if (backend->impl_->dynamic_rendering_enabled) {
        ext_bits |= kVkExtDynamicRendering;
    }
    if ((effective_api >= VK_API_VERSION_1_2 || has_ext(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME)) &&
        has_rp2_fns) {
        ext_bits |= kVkExtCreateRenderpass2;
    }
    if ((effective_api >= VK_API_VERSION_1_3 || has_ext(VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME)) &&
        has_copy2_fns) {
        ext_bits |= kVkExtCopyCommands2;
    }
    if ((effective_api >= VK_API_VERSION_1_1 ||
         has_ext(VK_KHR_DESCRIPTOR_UPDATE_TEMPLATE_EXTENSION_NAME)) &&
        has_dut_fns) {
        ext_bits |= kVkExtDescriptorUpdateTemplate;
    }
    if ((effective_api >= VK_API_VERSION_1_1 || has_ext(VK_KHR_BIND_MEMORY_2_EXTENSION_NAME)) &&
        has_bm2_fns) {
        ext_bits |= kVkExtBindMemory2;
    }
    if ((effective_api >= VK_API_VERSION_1_1 ||
         has_ext(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME)) &&
        has_gmr2_fns) {
        ext_bits |= kVkExtGetMemoryRequirements2;
    }
    if (effective_api >= VK_API_VERSION_1_1 || has_ext(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME)) {
        ext_bits |= kVkExtDedicatedAllocation;
    }
    if (backend->impl_->imageless_framebuffer_enabled) {
        ext_bits |= kVkExtImagelessFramebuffer;
    }
    if (effective_api >= VK_API_VERSION_1_1 || has_ext(VK_KHR_MAINTENANCE_1_EXTENSION_NAME)) {
        ext_bits |= kVkExtMaintenance1;
    }
    if (effective_api >= VK_API_VERSION_1_1 || has_ext(VK_KHR_MAINTENANCE_2_EXTENSION_NAME)) {
        ext_bits |= kVkExtMaintenance2;
    }
    if (effective_api >= VK_API_VERSION_1_1 || has_ext(VK_KHR_MAINTENANCE_3_EXTENSION_NAME)) {
        ext_bits |= kVkExtMaintenance3;
    }
    if (enabled_13.maintenance4 == VK_TRUE) {
        ext_bits |= kVkExtMaintenance4;
    }
    if (enabled_12.shaderFloat16 == VK_TRUE || enabled_12.shaderInt8 == VK_TRUE) {
        ext_bits |= kVkExtShaderFloat16Int8;
    }
    if (backend->impl_->inline_uniform_block_enabled) {
        ext_bits |= kVkExtInlineUniformBlock;
    }
    if (backend->impl_->extended_dynamic_state_enabled) {
        ext_bits |= kVkExtExtendedDynamicState;
    }
    if (backend->impl_->extended_dynamic_state2_enabled) {
        ext_bits |= kVkExtExtendedDynamicState2;
    }
    if (enabled_12.drawIndirectCount == VK_TRUE) {
        ext_bits |= kVkExtDrawIndirectCount;
    }
    if (backend->impl_->host_native_etc2) {
        ext_bits |= kVkExtNativeETC2;
    }
    if (backend->impl_->host_native_astc_ldr) {
        ext_bits |= kVkExtNativeASTC_LDR;
    }
    if (backend->transcoder_ != nullptr) {
        ext_bits |= kVkExtTranscodeETC2 | kVkExtTranscodeASTC_LDR;
    }

    auto probe_fmt = [&](VkFormat fmt) -> VkFormatProperties {
        VkFormatProperties fp{};
        if (vk.vkGetPhysicalDeviceFormatProperties != nullptr) {
            vk.vkGetPhysicalDeviceFormatProperties(phys_dev, fmt, &fp);
        }
        return fp;
    };
    constexpr VkFormatFeatureFlags kReqDepthOptimalFlags =
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT |
        VK_FORMAT_FEATURE_BLIT_DST_BIT;

    if ((probe_fmt(VK_FORMAT_D24_UNORM_S8_UINT).optimalTilingFeatures & kReqDepthOptimalFlags) ==
        kReqDepthOptimalFlags) {
        ext_bits |= kVkExtFmtD24UnormS8Uint;
    }
    if ((probe_fmt(VK_FORMAT_X8_D24_UNORM_PACK32).optimalTilingFeatures & kReqDepthOptimalFlags) ==
        kReqDepthOptimalFlags) {
        ext_bits |= kVkExtFmtX8D24UnormPack32;
    }
    if ((probe_fmt(VK_FORMAT_D16_UNORM).optimalTilingFeatures &
         VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u) {
        ext_bits |= kVkExtFmtD16UnormLinearFilter;
    }
    if ((probe_fmt(VK_FORMAT_D32_SFLOAT).optimalTilingFeatures &
         VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u) {
        ext_bits |= kVkExtFmtD32SfloatLinearFilter;
    }

    const VkFormatProperties fp_r32 = probe_fmt(VK_FORMAT_R32_SFLOAT);
    const VkFormatProperties fp_r32g32 = probe_fmt(VK_FORMAT_R32G32_SFLOAT);
    const VkFormatProperties fp_r32g32b32a32 = probe_fmt(VK_FORMAT_R32G32B32A32_SFLOAT);
    const VkFormatFeatureFlags r32_opt_common =
        fp_r32.optimalTilingFeatures & fp_r32g32.optimalTilingFeatures &
        fp_r32g32b32a32.optimalTilingFeatures;
    const VkFormatFeatureFlags r32_lin_common =
        fp_r32.linearTilingFeatures & fp_r32g32.linearTilingFeatures &
        fp_r32g32b32a32.linearTilingFeatures;
    if ((r32_opt_common & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u) {
        ext_bits |= kVkExtFmtR32FloatLinearFilter;
    }
    if ((r32_lin_common & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u) {
        ext_bits |= kVkExtFmtR32FloatLinearTilingFilter;
    }
    if ((r32_opt_common & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0u) {
        ext_bits |= kVkExtFmtR32FloatBlend;
    }

    caps.ext_bits = ext_bits;
    caps.max_per_stage_resources = lim.maxPerStageResources;

    caps.device_local_heap_bytes = dev_local_heap_bytes;
    caps.host_visible_heap_bytes = host_vis_heap_bytes;
    caps.min_uniform_buffer_offset_alignment = std::max<uint64_t>(1ULL, lim.minUniformBufferOffsetAlignment);
    caps.min_storage_buffer_offset_alignment = std::max<uint64_t>(1ULL, lim.minStorageBufferOffsetAlignment);
    caps.min_texel_buffer_offset_alignment = std::max<uint64_t>(1ULL, lim.minTexelBufferOffsetAlignment);
    caps.buffer_image_granularity = std::max<uint64_t>(1ULL, lim.bufferImageGranularity);
    caps.non_coherent_atom_size = backend->impl_->non_coherent_atom_size;

    caps.max_image_dimension_2d = lim.maxImageDimension2D;
    caps.max_image_dimension_3d = lim.maxImageDimension3D;
    caps.max_image_dimension_cube = lim.maxImageDimensionCube;
    caps.max_image_array_layers = lim.maxImageArrayLayers;
    caps.max_uniform_buffer_range = lim.maxUniformBufferRange;
    caps.max_storage_buffer_range = lim.maxStorageBufferRange;
    caps.max_push_constants_size = lim.maxPushConstantsSize;
    caps.max_memory_allocation_count = lim.maxMemoryAllocationCount;
    caps.max_sampler_allocation_count = lim.maxSamplerAllocationCount;
    caps.max_bound_descriptor_sets = lim.maxBoundDescriptorSets;
    caps.max_per_stage_descriptor_samplers = lim.maxPerStageDescriptorSamplers;
    caps.max_per_stage_descriptor_uniform_buffers = lim.maxPerStageDescriptorUniformBuffers;
    caps.max_per_stage_descriptor_storage_buffers = lim.maxPerStageDescriptorStorageBuffers;
    caps.max_per_stage_descriptor_sampled_images = lim.maxPerStageDescriptorSampledImages;
    caps.max_per_stage_descriptor_storage_images = lim.maxPerStageDescriptorStorageImages;
    caps.max_color_attachments = lim.maxColorAttachments;
    caps.max_compute_work_group_invocations = lim.maxComputeWorkGroupInvocations;
    std::memcpy(
        caps.max_compute_work_group_count,
        lim.maxComputeWorkGroupCount,
        sizeof(caps.max_compute_work_group_count));
    std::memcpy(
        caps.max_compute_work_group_size,
        lim.maxComputeWorkGroupSize,
        sizeof(caps.max_compute_work_group_size));
    caps.max_compute_shared_memory_size = lim.maxComputeSharedMemorySize;
    caps.max_framebuffer_width = lim.maxFramebufferWidth;
    caps.max_framebuffer_height = lim.maxFramebufferHeight;
    caps.max_viewports = lim.maxViewports;
    caps.max_vertex_input_attributes = lim.maxVertexInputAttributes;
    caps.max_vertex_input_bindings = lim.maxVertexInputBindings;
    caps.max_vertex_input_attribute_offset = lim.maxVertexInputAttributeOffset;
    caps.max_vertex_input_binding_stride = lim.maxVertexInputBindingStride;
    caps.max_vertex_output_components = lim.maxVertexOutputComponents;
    caps.max_fragment_input_components = lim.maxFragmentInputComponents;
    caps.max_fragment_output_attachments = lim.maxFragmentOutputAttachments;
    caps.max_draw_indexed_index_value = lim.maxDrawIndexedIndexValue;
    caps.max_draw_indirect_count = lim.maxDrawIndirectCount;
    caps.max_inline_uniform_block_size =
        (effective_api >= VK_API_VERSION_1_3) ? props_13.maxInlineUniformBlockSize
                                              : props_iub.maxInlineUniformBlockSize;
    caps.max_per_stage_descriptor_inline_uniform_blocks =
        (effective_api >= VK_API_VERSION_1_3) ? props_13.maxPerStageDescriptorInlineUniformBlocks
                                              : props_iub.maxPerStageDescriptorInlineUniformBlocks;
    caps.max_descriptor_set_inline_uniform_blocks =
        (effective_api >= VK_API_VERSION_1_3) ? props_13.maxDescriptorSetInlineUniformBlocks
                                              : props_iub.maxDescriptorSetInlineUniformBlocks;
    caps.subgroup_size =
        (effective_api >= VK_API_VERSION_1_2) ? props_11.subgroupSize : props_subgroup.subgroupSize;
    backend->impl_->subgroup_supported_operations =
        (effective_api >= VK_API_VERSION_1_2) ? static_cast<uint32_t>(props_11.subgroupSupportedOperations)
                                              : static_cast<uint32_t>(props_subgroup.supportedOperations);
    caps.supported_sample_counts_color = lim.framebufferColorSampleCounts;
    caps.supported_sample_counts_depth = lim.framebufferDepthSampleCounts;
    caps.max_sampler_anisotropy = lim.maxSamplerAnisotropy;
    caps.max_sampler_lod_bias = lim.maxSamplerLodBias;
    caps.timestamp_period = lim.timestampPeriod;
    std::memcpy(
        caps.pipeline_cache_uuid,
        full_props2.properties.pipelineCacheUUID,
        sizeof(caps.pipeline_cache_uuid));
    std::snprintf(caps.device_name, sizeof(caps.device_name), "%s", full_props2.properties.deviceName);
    backend->impl_->host_caps = caps;

    // Initialize per-UID VkDevicePool (1 system VkDevice + up to K = 16 isolated app-UID VkDevices).
    {
        auto sys_entry = std::make_shared<VkDevicePoolEntry>();
        sys_entry->uid = 0u;
        sys_entry->is_system = true;
        sys_entry->bda_enabled = backend->impl_->bda_enabled;
        sys_entry->device = backend->impl_->device;
        sys_entry->queue = backend->impl_->queue;
        sys_entry->graphics_queue_family = backend->impl_->graphics_queue_family;
        sys_entry->transient_cmd_pool = backend->impl_->cmd_pool;
        sys_entry->pipeline_cache = backend->impl_->pipeline_cache;
        sys_entry->vk = backend->impl_->vk;
        sys_entry->vkGetBufferDeviceAddress = backend->impl_->vkGetBufferDeviceAddress;

        VkDevicePoolCallbacks pool_cbs{};
        pool_cbs.create_device = [raw](uint32_t uid, bool /*is_system*/)
            -> std::expected<std::shared_ptr<VkDevicePoolEntry>, VkResult> {
            const auto& tpl = raw->impl_->device_template;
            VkPhysicalDeviceFeatures2 f2 = tpl.enabled_f2;
            VkPhysicalDeviceVulkan11Features f11 = tpl.enabled_11;
            VkPhysicalDeviceVulkan12Features f12 = tpl.enabled_12;
            VkPhysicalDeviceVulkan13Features f13 = tpl.enabled_13;
            VkPhysicalDeviceExtendedDynamicStateFeaturesEXT feds = tpl.enabled_eds;
            VkPhysicalDeviceExtendedDynamicState2FeaturesEXT feds2 = tpl.enabled_eds2;
            VkPhysicalDevice16BitStorageFeatures f16 = tpl.en_16bit;
            VkPhysicalDeviceMultiviewFeatures fmv = tpl.en_mv;
            VkPhysicalDeviceShaderDrawParametersFeatures fsdp = tpl.en_sdp;
            VkPhysicalDeviceTimelineSemaphoreFeatures ftl = tpl.en_tl;
            VkPhysicalDeviceShaderFloat16Int8Features ff16i8 = tpl.en_f16i8;
            VkPhysicalDeviceImagelessFramebufferFeatures fimfb = tpl.en_imfb;
            VkPhysicalDeviceHostQueryResetFeatures fhqr = tpl.en_hqr;
            VkPhysicalDeviceSynchronization2Features fsync2 = tpl.en_sync2;
            VkPhysicalDeviceDynamicRenderingFeatures fdyn = tpl.en_dynren;
            VkPhysicalDeviceInlineUniformBlockFeatures fiub = tpl.en_iub;
            VkPhysicalDeviceMaintenance4Features fm4 = tpl.en_m4;

            std::vector<const char*> ext_ptrs;
            ext_ptrs.reserve(tpl.enabled_ext_names.size());
            for (const auto& s : tpl.enabled_ext_names) {
                ext_ptrs.push_back(s.c_str());
            }
            auto has_tpl_ext = [&](const char* name) {
                return std::any_of(tpl.enabled_ext_names.begin(), tpl.enabled_ext_names.end(),
                                   [&](const std::string& s) { return s == name; });
            };

            void** tail = &f2.pNext;
            f2.pNext = nullptr;
            if (tpl.effective_api >= VK_API_VERSION_1_2) {
                chain_pnext(tail, &f11, &f11.pNext);
                chain_pnext(tail, &f12, &f12.pNext);
            } else {
                chain_pnext(tail, &f16, &f16.pNext);
                chain_pnext(tail, &fmv, &fmv.pNext);
                chain_pnext(tail, &fsdp, &fsdp.pNext);
                if (has_tpl_ext(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) { chain_pnext(tail, &ftl, &ftl.pNext); }
                if (has_tpl_ext(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) { chain_pnext(tail, &ff16i8, &ff16i8.pNext); }
                if (has_tpl_ext(VK_KHR_IMAGELESS_FRAMEBUFFER_EXTENSION_NAME)) { chain_pnext(tail, &fimfb, &fimfb.pNext); }
                if (has_tpl_ext(VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME)) { chain_pnext(tail, &fhqr, &fhqr.pNext); }
            }
            if (tpl.effective_api >= VK_API_VERSION_1_3) {
                chain_pnext(tail, &f13, &f13.pNext);
            } else {
                if (has_tpl_ext(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) { chain_pnext(tail, &fsync2, &fsync2.pNext); }
                if (has_tpl_ext(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) { chain_pnext(tail, &fdyn, &fdyn.pNext); }
                if (has_tpl_ext(VK_EXT_INLINE_UNIFORM_BLOCK_EXTENSION_NAME)) { chain_pnext(tail, &fiub, &fiub.pNext); }
                if (has_tpl_ext(VK_KHR_MAINTENANCE_4_EXTENSION_NAME)) { chain_pnext(tail, &fm4, &fm4.pNext); }
            }
            if (has_tpl_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) && feds.extendedDynamicState == VK_TRUE) {
                chain_pnext(tail, &feds, &feds.pNext);
            }
            if (has_tpl_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME) && feds2.extendedDynamicState2 == VK_TRUE) {
                chain_pnext(tail, &feds2, &feds2.pNext);
            }

            const float prio = 1.0f;
            VkDeviceQueueCreateInfo qci{};
            qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            qci.queueFamilyIndex = raw->impl_->graphics_queue_family;
            qci.queueCount = 1u;
            qci.pQueuePriorities = &prio;

            VkDeviceCreateInfo dci{};
            dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
            dci.pNext = &f2;
            dci.queueCreateInfoCount = 1u;
            dci.pQueueCreateInfos = &qci;
            dci.enabledExtensionCount = static_cast<uint32_t>(ext_ptrs.size());
            dci.ppEnabledExtensionNames = ext_ptrs.data();

            auto entry = std::make_shared<VkDevicePoolEntry>();
            entry->uid = uid;
            entry->is_system = false;
            entry->graphics_queue_family = raw->impl_->graphics_queue_family;
            entry->vk = raw->impl_->vk;

            const VkResult cr = raw->impl_->vk.vkCreateDevice(
                raw->impl_->physical_device, &dci, nullptr, &entry->device);
            if (cr != VK_SUCCESS || entry->device == VK_NULL_HANDLE) {
                return std::unexpected((cr != VK_SUCCESS) ? cr : VK_ERROR_OUT_OF_DEVICE_MEMORY);
            }
            if (!entry->vk.load_device(entry->device)) {
                raw->impl_->vk.vkDestroyDevice(entry->device, nullptr);
                return std::unexpected(VK_ERROR_INITIALIZATION_FAILED);
            }
            entry->vkGetBufferDeviceAddress = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
                entry->vk.vkGetDeviceProcAddr(entry->device, "vkGetBufferDeviceAddress"));
            if (entry->vkGetBufferDeviceAddress == nullptr) {
                entry->vkGetBufferDeviceAddress = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
                    entry->vk.vkGetDeviceProcAddr(entry->device, "vkGetBufferDeviceAddressKHR"));
            }
            entry->bda_enabled =
                raw->impl_->bda_enabled && (entry->vkGetBufferDeviceAddress != nullptr);

            entry->vk.vkGetDeviceQueue(entry->device, entry->graphics_queue_family, 0u, &entry->queue);

            VkCommandPoolCreateInfo pci{};
            pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            pci.queueFamilyIndex = entry->graphics_queue_family;
            pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            if (entry->vk.vkCreateCommandPool(entry->device, &pci, nullptr, &entry->transient_cmd_pool) != VK_SUCCESS) {
                entry->vk.vkDestroyDevice(entry->device, nullptr);
                return std::unexpected(VK_ERROR_OUT_OF_DEVICE_MEMORY);
            }

            // Per-UID brokered pipeline cache ("vk_pcache_uid_<uid>.bin").
            if (entry->vk.vkCreatePipelineCache != nullptr) {
                std::vector<uint8_t> init_blob;
                bool valid_blob = false;
                const std::string cache_name = "vk_pcache_uid_" + std::to_string(uid) + ".bin";
                if (raw->impl_->external_blob_cache != nullptr || !raw->impl_->shader_cache_dir.empty()) {
                    auto cand = (raw->impl_->external_blob_cache != nullptr)
                                    ? raw->impl_->external_blob_cache->load_named_blob(
                                          cache_name, raw->impl_->shader_cache_max_bytes)
                                    : read_file_bounded(
                                          raw->impl_->shader_cache_dir / cache_name,
                                          raw->impl_->shader_cache_max_bytes);
                    if (validate_vk_pipeline_cache_header(
                            cand,
                            raw->impl_->phys_vendor_id,
                            raw->impl_->phys_device_id,
                            raw->impl_->pipeline_cache_uuid)) {
                        init_blob = std::move(cand);
                        valid_blob = true;
                    }
                }
                VkPipelineCacheCreateInfo pc_ci{};
                pc_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
                if (valid_blob && !init_blob.empty()) {
                    pc_ci.initialDataSize = init_blob.size();
                    pc_ci.pInitialData = init_blob.data();
                }
                (void)entry->vk.vkCreatePipelineCache(entry->device, &pc_ci, nullptr, &entry->pipeline_cache);
            }

            VkDevicePoolEntry* const raw_entry = entry.get();
            entry->sync_thread = std::make_unique<VulkanSyncThread>(
                [raw_entry](uint64_t fence_raw, uint64_t timeout_ns) -> int32_t {
                    const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
                    return static_cast<int32_t>(raw_entry->vk.vkWaitForFences(
                        raw_entry->device, 1u, &fence, VK_TRUE, timeout_ns));
                },
                [raw, raw_entry](uint64_t fence_raw) {
                    const auto fence = reinterpret_cast<VkFence>(static_cast<uintptr_t>(fence_raw));
                    if (fence != VK_NULL_HANDLE && raw_entry->vk.vkDestroyFence != nullptr) {
                        raw_entry->vk.vkDestroyFence(raw_entry->device, fence, nullptr);
                        raw->live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
                    }
                },
                [raw](uint64_t sync_id) {
                    if (auto* asg = raw->asg_device_.load(std::memory_order_acquire)) {
                        asg->signal_sync_irq(sync_id);
                    }
                    SyncIrqCallback cb;
                    {
                        std::lock_guard lock(raw->sync_irq_cb_mutex_);
                        cb = raw->sync_irq_cb_;
                    }
                    if (cb) {
                        cb(sync_id);
                    }
                });

            return entry;
        };
        pool_cbs.wait_idle = [](VkDevicePoolEntry& entry) noexcept {
            if (entry.device != VK_NULL_HANDLE && entry.vk.vkDeviceWaitIdle != nullptr) {
                std::lock_guard q_lock(entry.queue_mutex);
                (void)entry.vk.vkDeviceWaitIdle(entry.device);
            }
            if (entry.sync_thread) {
                entry.sync_thread->stop();
            }
        };
        pool_cbs.destroy_device = [raw](VkDevicePoolEntry& entry) noexcept {
            if (entry.device == VK_NULL_HANDLE) {
                return;
            }
            if (entry.vk.vkDeviceWaitIdle != nullptr) {
                std::lock_guard q_lock(entry.queue_mutex);
                (void)entry.vk.vkDeviceWaitIdle(entry.device);
            }
            if (entry.sync_thread) {
                entry.sync_thread->stop();
                entry.sync_thread.reset();
            }
            if (entry.pipeline_cache != VK_NULL_HANDLE) {
                if (entry.vk.vkGetPipelineCacheData != nullptr &&
                    (raw->impl_->external_blob_cache != nullptr || !raw->impl_->shader_cache_dir.empty())) {
                    size_t sz = 0u;
                    if (entry.vk.vkGetPipelineCacheData(entry.device, entry.pipeline_cache, &sz, nullptr) == VK_SUCCESS &&
                        sz >= 32u && sz <= raw->impl_->shader_cache_max_bytes) {
                        std::vector<uint8_t> blob(sz);
                        if (entry.vk.vkGetPipelineCacheData(entry.device, entry.pipeline_cache, &sz, blob.data()) == VK_SUCCESS &&
                            sz >= 32u) {
                            blob.resize(sz);
                            const std::string cname = "vk_pcache_uid_" + std::to_string(entry.uid) + ".bin";
                            if (raw->impl_->external_blob_cache != nullptr) {
                                (void)raw->impl_->external_blob_cache->save_named_blob(cname, blob);
                            } else {
                                (void)write_file_atomic(raw->impl_->shader_cache_dir / cname, blob);
                            }
                        }
                    }
                }
                if (entry.vk.vkDestroyPipelineCache != nullptr) {
                    entry.vk.vkDestroyPipelineCache(entry.device, entry.pipeline_cache, nullptr);
                }
                entry.pipeline_cache = VK_NULL_HANDLE;
            }
            if (entry.transient_cmd_pool != VK_NULL_HANDLE && entry.vk.vkDestroyCommandPool != nullptr) {
                entry.vk.vkDestroyCommandPool(entry.device, entry.transient_cmd_pool, nullptr);
                entry.transient_cmd_pool = VK_NULL_HANDLE;
            }
            if (entry.vk.vkDestroyDevice != nullptr) {
                entry.vk.vkDestroyDevice(entry.device, nullptr);
            }
            entry.device = VK_NULL_HANDLE;
        };

        backend->impl_->device_pool = std::make_unique<VkDevicePool>(std::move(pool_cbs));
        backend->impl_->device_pool->attach_external_system_entry(std::move(sys_entry));
    }

    return backend;
}

qiv::devices::RenderSessionFactory VulkanBackend::create_session_factory(AngleBackend* angle_fallback) {
    qiv::devices::RenderSessionFactory angle_factory =
        (angle_fallback != nullptr) ? angle_fallback->create_session_factory() : nullptr;
    return [this, angle_fallback, angle_factory](uint32_t ctx_id) -> std::unique_ptr<qiv::devices::IAsgContextHandler> {
        auto fallback = angle_factory ? angle_factory(ctx_id) : nullptr;
        return std::make_unique<VulkanAsgSession>(*this, angle_fallback, std::move(fallback));
    };
}

std::expected<uint32_t, std::string> VulkanBackend::create_shared_color_buffer(
    uint32_t width,
    uint32_t height) {
    if (width == 0u || height == 0u || width > kMaxDimension || height > kMaxDimension) {
        return std::unexpected("VulkanBackend::create_shared_color_buffer: invalid dimensions");
    }
    if (!impl_) {
        return std::unexpected("VulkanBackend::create_shared_color_buffer: backend not initialized");
    }
    std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->shut_down.load(std::memory_order_acquire) || impl_->device == VK_NULL_HANDLE || !ui_device_) {
        return std::unexpected("VulkanBackend::create_shared_color_buffer: backend not initialized");
    }

    {
        std::lock_guard lock(impl_->cb_mutex);
        if (impl_->color_buffers.size() >= kMaxSharedColorBuffers) {
            return std::unexpected("VulkanBackend::create_shared_color_buffer: ColorBuffer limit reached");
        }
    }

    Impl::SharedColorBuffer cb{};
    cb.width = width;
    cb.height = height;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1u;
    desc.ArraySize = 1u;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc = {1u, 0u};
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    HRESULT hr = ui_device_->CreateTexture2D(&desc, nullptr, &cb.d3d_texture);
    if (FAILED(hr) || !cb.d3d_texture) {
        return std::unexpected(format_hr_err("CreateTexture2D(DXGI shared)", hr));
    }
    hr = ui_device_->CreateShaderResourceView(cb.d3d_texture.Get(), nullptr, &cb.d3d_srv);
    if (FAILED(hr) || !cb.d3d_srv) {
        return std::unexpected(format_hr_err("CreateShaderResourceView(DXGI shared)", hr));
    }
    hr = cb.d3d_texture.As(&cb.keyed_mutex);
    if (FAILED(hr) || !cb.keyed_mutex) {
        return std::unexpected(format_hr_err("QueryInterface(IDXGIKeyedMutex)", hr));
    }

    Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res1;
    hr = cb.d3d_texture.As(&dxgi_res1);
    if (FAILED(hr) || !dxgi_res1) {
        return std::unexpected(format_hr_err("QueryInterface(IDXGIResource1)", hr));
    }
    HANDLE nt_handle = nullptr;
    hr = dxgi_res1->CreateSharedHandle(
        nullptr,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
        nullptr,
        &nt_handle);
    if (FAILED(hr) || nt_handle == nullptr) {
        return std::unexpected(format_hr_err("CreateSharedHandle", hr));
    }

    auto cleanup_on_fail = [&]() {
        if (nt_handle != nullptr) {
            CloseHandle(nt_handle);
            nt_handle = nullptr;
        }
        impl_->release_color_buffer_handles(cb, live_vk_handles_);
    };

    auto& vk = impl_->vk;
    VkMemoryWin32HandlePropertiesKHR handle_props{};
    handle_props.sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR;
    VkResult res = vk.vkGetMemoryWin32HandlePropertiesKHR(
        impl_->device,
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
        nt_handle,
        &handle_props);
    if (res != VK_SUCCESS || handle_props.memoryTypeBits == 0u) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkGetMemoryWin32HandlePropertiesKHR", res));
    }

    VkExternalMemoryImageCreateInfo ext_img_ci{};
    ext_img_ci.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    ext_img_ci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

    VkImageCreateInfo img_ci{};
    img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    img_ci.pNext = &ext_img_ci;
    img_ci.imageType = VK_IMAGE_TYPE_2D;
    img_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    img_ci.extent = {width, height, 1u};
    img_ci.mipLevels = 1u;
    img_ci.arrayLayers = 1u;
    img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
    img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    img_ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // Vulkan requires UNDEFINED at vkCreateImage; all runtime transitions use VK_IMAGE_LAYOUT_GENERAL.
    img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    res = vk.vkCreateImage(impl_->device, &img_ci, nullptr, &cb.vk_image);
    if (res != VK_SUCCESS || cb.vk_image == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkCreateImage", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    VkMemoryRequirements mem_reqs{};
    vk.vkGetImageMemoryRequirements(impl_->device, cb.vk_image, &mem_reqs);
    VkPhysicalDeviceMemoryProperties phys_mem{};
    vk.vkGetPhysicalDeviceMemoryProperties(impl_->physical_device, &phys_mem);
    const uint32_t valid_bits = mem_reqs.memoryTypeBits & handle_props.memoryTypeBits;
    uint32_t mem_type = UINT32_MAX;
    for (uint32_t i = 0u; i < phys_mem.memoryTypeCount; ++i) {
        if ((valid_bits & (1u << i)) != 0u) {
            mem_type = i;
            break;
        }
    }
    if (mem_type == UINT32_MAX) {
        cleanup_on_fail();
        return std::unexpected("VulkanBackend: no compatible memory type for imported DXGI NT handle");
    }

    VkMemoryDedicatedAllocateInfo dedicated_ai{};
    dedicated_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated_ai.image = cb.vk_image;

    VkImportMemoryWin32HandleInfoKHR import_info{};
    import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    import_info.pNext = &dedicated_ai;
    import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    import_info.handle = nt_handle;

    VkMemoryAllocateInfo mem_ai{};
    mem_ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mem_ai.pNext = &import_info;
    mem_ai.allocationSize = mem_reqs.size;
    mem_ai.memoryTypeIndex = mem_type;

    res = vk.vkAllocateMemory(impl_->device, &mem_ai, nullptr, &cb.vk_memory);
    CloseHandle(nt_handle);
    nt_handle = nullptr;
    if (res != VK_SUCCESS || cb.vk_memory == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkAllocateMemory(import NT handle)", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    res = vk.vkBindImageMemory(impl_->device, cb.vk_image, cb.vk_memory, 0u);
    if (res != VK_SUCCESS) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkBindImageMemory", res));
    }

    VkImageViewCreateInfo view_ci{};
    view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_ci.image = cb.vk_image;
    view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    view_ci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    res = vk.vkCreateImageView(impl_->device, &view_ci, nullptr, &cb.vk_view);
    if (res != VK_SUCCESS || cb.vk_view == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkCreateImageView", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    VkFramebufferCreateInfo fb_ci{};
    fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb_ci.renderPass = impl_->render_pass;
    fb_ci.attachmentCount = 1u;
    fb_ci.pAttachments = &cb.vk_view;
    fb_ci.width = width;
    fb_ci.height = height;
    fb_ci.layers = 1u;
    res = vk.vkCreateFramebuffer(impl_->device, &fb_ci, nullptr, &cb.vk_fb);
    if (res != VK_SUCCESS || cb.vk_fb == VK_NULL_HANDLE) {
        cleanup_on_fail();
        return std::unexpected(format_vk_err("vkCreateFramebuffer", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    std::lock_guard lock(impl_->cb_mutex);
    const uint32_t id = impl_->next_cb_id++;
    impl_->color_buffers.emplace(id, std::move(cb));
    return id;
}

void VulkanBackend::destroy_shared_color_buffer(uint32_t color_buffer_id) noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->shut_down.load(std::memory_order_acquire)) {
        return;
    }
    Impl::SharedColorBuffer cb{};
    {
        std::lock_guard lock(impl_->cb_mutex);
        auto it = impl_->color_buffers.find(color_buffer_id);
        if (it == impl_->color_buffers.end()) {
            return;
        }
        cb = std::move(it->second);
        impl_->color_buffers.erase(it);
    }
    const uint64_t serial = cb.last_submitted_serial;
    const std::function<void()> release = [this, cb = std::move(cb)]() mutable {
        impl_->release_color_buffer_handles(cb, live_vk_handles_);
    };
    if (impl_->sync_thread &&
        !impl_->sync_thread->wait_for_serial(serial, 2000u) &&
        impl_->sync_thread->defer_until_serial(serial, release)) {
        return;
    }
    release();
}

std::expected<uint64_t, std::string> VulkanBackend::submit_split_clear_and_present(
    uint32_t color_buffer_id,
    const float top_rgba[4],
    const float bottom_rgba[4],
    uint64_t sync_id) {
    if (!impl_) {
        return std::unexpected("VulkanBackend::submit_split_clear_and_present: backend not initialized");
    }
    std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->shut_down.load(std::memory_order_acquire) || impl_->device == VK_NULL_HANDLE || !impl_->sync_thread) {
        return std::unexpected("VulkanBackend::submit_split_clear_and_present: backend not initialized");
    }
    if (top_rgba == nullptr || bottom_rgba == nullptr) {
        return std::unexpected("VulkanBackend::submit_split_clear_and_present: null clear colors");
    }

    VkImage vk_image = VK_NULL_HANDLE;
    VkDeviceMemory vk_memory = VK_NULL_HANDLE;
    VkFramebuffer vk_fb = VK_NULL_HANDLE;
    uint32_t width = 0u;
    uint32_t height = 0u;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d_tex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> d3d_srv;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> keyed_mutex;

    {
        std::lock_guard lock(impl_->cb_mutex);
        auto it = impl_->color_buffers.find(color_buffer_id);
        if (it == impl_->color_buffers.end()) {
            return std::unexpected("VulkanBackend::submit_split_clear_and_present: unknown ColorBuffer");
        }
        auto& cb = it->second;
        vk_image = cb.vk_image;
        vk_memory = cb.vk_memory;
        vk_fb = cb.vk_fb;
        width = cb.width;
        height = cb.height;
        d3d_tex = cb.d3d_texture;
        d3d_srv = cb.d3d_srv;
        keyed_mutex = cb.keyed_mutex;
    }

    auto& vk = impl_->vk;
    auto free_cmd_buf = [this](VkCommandBuffer buf) {
        if (buf == VK_NULL_HANDLE) {
            return;
        }
        std::lock_guard pool_lock(impl_->cmd_pool_mutex);
        if (impl_->device != VK_NULL_HANDLE && impl_->cmd_pool != VK_NULL_HANDLE &&
            impl_->vk.vkFreeCommandBuffers != nullptr) {
            impl_->vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &buf);
        }
        live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
    };

    VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
    VkResult res = VK_SUCCESS;
    {
        // Hold cmd_pool_mutex across allocate + record + end so VulkanSyncThread's
        // vkFreeCommandBuffers never violates VkCommandPool external synchronization.
        std::lock_guard pool_lock(impl_->cmd_pool_mutex);
        VkCommandBufferAllocateInfo cb_ai{};
        cb_ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cb_ai.commandPool = impl_->cmd_pool;
        cb_ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb_ai.commandBufferCount = 1u;
        res = vk.vkAllocateCommandBuffers(impl_->device, &cb_ai, &cmd_buf);
        if (res != VK_SUCCESS || cmd_buf == VK_NULL_HANDLE) {
            return std::unexpected(format_vk_err("vkAllocateCommandBuffers", res));
        }
        live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

        VkCommandBufferBeginInfo begin_info{};
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        res = vk.vkBeginCommandBuffer(cmd_buf, &begin_info);
        if (res != VK_SUCCESS) {
            vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &cmd_buf);
            live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
            return std::unexpected(format_vk_err("vkBeginCommandBuffer", res));
        }

        // External acquire strictly from VK_IMAGE_LAYOUT_GENERAL (Pitfall #7).
        VkImageMemoryBarrier acquire_barrier{};
        acquire_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        acquire_barrier.srcAccessMask = 0u;
        acquire_barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        acquire_barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        acquire_barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        acquire_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        acquire_barrier.dstQueueFamilyIndex = impl_->graphics_queue_family;
        acquire_barrier.image = vk_image;
        acquire_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.vkCmdPipelineBarrier(
            cmd_buf,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            0u,
            0u, nullptr,
            0u, nullptr,
            1u, &acquire_barrier);

        VkRenderPassBeginInfo rp_begin{};
        rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rp_begin.renderPass = impl_->render_pass;
        rp_begin.framebuffer = vk_fb;
        rp_begin.renderArea = {{0, 0}, {width, height}};
        vk.vkCmdBeginRenderPass(cmd_buf, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

        const uint32_t top_h = height / 2u;
        const uint32_t bot_h = height - top_h;

        VkClearAttachment top_att{};
        top_att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        top_att.colorAttachment = 0u;
        std::memcpy(top_att.clearValue.color.float32, top_rgba, 4u * sizeof(float));
        VkClearRect top_rect{{{0, 0}, {width, top_h}}, 0u, 1u};
        vk.vkCmdClearAttachments(cmd_buf, 1u, &top_att, 1u, &top_rect);

        VkClearAttachment bot_att{};
        bot_att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bot_att.colorAttachment = 0u;
        std::memcpy(bot_att.clearValue.color.float32, bottom_rgba, 4u * sizeof(float));
        VkClearRect bot_rect{{{0, static_cast<int32_t>(top_h)}, {width, bot_h}}, 0u, 1u};
        vk.vkCmdClearAttachments(cmd_buf, 1u, &bot_att, 1u, &bot_rect);

        vk.vkCmdEndRenderPass(cmd_buf);

        // External release back to D3D11 in VK_IMAGE_LAYOUT_GENERAL.
        VkImageMemoryBarrier release_barrier{};
        release_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        release_barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        release_barrier.dstAccessMask = 0u;
        release_barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        release_barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        release_barrier.srcQueueFamilyIndex = impl_->graphics_queue_family;
        release_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        release_barrier.image = vk_image;
        release_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.vkCmdPipelineBarrier(
            cmd_buf,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0u,
            0u, nullptr,
            0u, nullptr,
            1u, &release_barrier);

        res = vk.vkEndCommandBuffer(cmd_buf);
        if (res != VK_SUCCESS) {
            vk.vkFreeCommandBuffers(impl_->device, impl_->cmd_pool, 1u, &cmd_buf);
            live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
            return std::unexpected(format_vk_err("vkEndCommandBuffer", res));
        }
    }

    VkFenceCreateInfo fence_ci{};
    fence_ci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    res = vk.vkCreateFence(impl_->device, &fence_ci, nullptr, &fence);
    if (res != VK_SUCCESS || fence == VK_NULL_HANDLE) {
        free_cmd_buf(cmd_buf);
        return std::unexpected(format_vk_err("vkCreateFence", res));
    }
    live_vk_handles_.fetch_add(1u, std::memory_order_relaxed);

    const uint64_t acquire_key = 0ULL;
    const uint32_t acquire_timeout_ms = 1000u;
    const uint64_t release_key = 0ULL;
    VkWin32KeyedMutexAcquireReleaseInfoKHR km_info{};
    km_info.sType = VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR;
    km_info.acquireCount = 1u;
    km_info.pAcquireSyncs = &vk_memory;
    km_info.pAcquireKeys = &acquire_key;
    km_info.pAcquireTimeouts = &acquire_timeout_ms;
    km_info.releaseCount = 1u;
    km_info.pReleaseSyncs = &vk_memory;
    km_info.pReleaseKeys = &release_key;

    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.pNext = &km_info;
    submit_info.commandBufferCount = 1u;
    submit_info.pCommandBuffers = &cmd_buf;

    uint64_t serial = 0ULL;
    const uint64_t fence_raw = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fence));
    {
        std::lock_guard q_lock(impl_->queue_mutex);
        serial = next_serial_.fetch_add(1ULL, std::memory_order_relaxed);
        const bool accepted = impl_->sync_thread->submit_fence(
            {fence_raw, sync_id, serial, true},
            [&](VulkanSyncThread::FenceSubmission&) {
                res = vk.vkQueueSubmit(impl_->queue, 1u, &submit_info, fence);
                if (res == VK_SUCCESS) {
                    vk_submissions_count_.fetch_add(1ULL, std::memory_order_relaxed);
                }
                return res == VK_SUCCESS;
            },
            [this, free_cmd_buf, cmd_buf, d3d_tex, d3d_srv, keyed_mutex, width, height]() {
                free_cmd_buf(cmd_buf);
                if (presenter_ != nullptr) {
                    PublishedFrame frame{};
                    frame.srv = d3d_srv;
                    frame.texture = d3d_tex;
                    frame.keyed_mutex = keyed_mutex;
                    frame.width = width;
                    frame.height = height;
                    frame.frame_seq = frame_seq_.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
                    frame.y_inverted = false;
                    presenter_->publish(std::move(frame));
                }
            },
            [free_cmd_buf, cmd_buf]() { free_cmd_buf(cmd_buf); });
        if (!accepted) {
            res = VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    if (res != VK_SUCCESS) {
        vk.vkDestroyFence(impl_->device, fence, nullptr);
        live_vk_handles_.fetch_sub(1u, std::memory_order_relaxed);
        free_cmd_buf(cmd_buf);
        return std::unexpected(format_vk_err("vkQueueSubmit", res));
    }
    {
        std::lock_guard lock(impl_->cb_mutex);
        if (auto it = impl_->color_buffers.find(color_buffer_id); it != impl_->color_buffers.end()) {
            it->second.last_submitted_serial = serial;
        }
    }

    return serial;
}

bool VulkanBackend::process_vk_wire_packet(
    const uint8_t* data,
    size_t len,
    uint64_t& out_serial) {
    QivVkPacketHeader hdr{};
    if (!validate_vk_packet_header(data, len, hdr)) {
        return false;
    }
    out_serial = next_serial_.fetch_add(1ULL, std::memory_order_relaxed);
    if (hdr.sync_id != 0ULL) {
        if (auto* asg = asg_device_.load(std::memory_order_acquire)) {
            asg->signal_sync_irq(hdr.sync_id);
        }
        SyncIrqCallback cb;
        {
            std::lock_guard lock(sync_irq_cb_mutex_);
            cb = sync_irq_cb_;
        }
        if (cb) {
            cb(hdr.sync_id);
        }
    }
    return true;
}

const QivVkHostCapsPayload& VulkanBackend::host_caps() const noexcept {
    return impl_->host_caps;
}

std::unique_ptr<VulkanWireDecoder> VulkanBackend::create_wire_decoder(
    AngleBackend* angle_backend,
    qiv::devices::GuestPrincipal principal) {
    if (!impl_) {
        return nullptr;
    }
    std::lock_guard lifecycle_lock(impl_->lifecycle_mutex);
    if (impl_->shut_down.load(std::memory_order_acquire) ||
        impl_->device == VK_NULL_HANDLE) {
        return nullptr;
    }
    std::shared_ptr<VkDeviceLease> lease_keepalive;
    VkDevicePoolEntry* leased_entry = nullptr;
    if (impl_->device_pool) {
        auto lease_res = impl_->device_pool->acquire_for_principal(principal);
        if (!lease_res.has_value()) {
            return nullptr;
        }
        lease_keepalive = std::make_shared<VkDeviceLease>(std::move(*lease_res));
        leased_entry = lease_keepalive->entry().get();
    }

    VulkanHostServices svc{};
    svc.instance = impl_->instance;
    svc.physical_device = impl_->physical_device;
    const bool use_isolated_entry = (leased_entry != nullptr && !leased_entry->is_system);
    svc.device = use_isolated_entry ? leased_entry->device : impl_->device;
    svc.queue = use_isolated_entry ? leased_entry->queue : impl_->queue;
    svc.graphics_queue_family = impl_->graphics_queue_family;
    svc.pipeline_cache = use_isolated_entry ? leased_entry->pipeline_cache : impl_->pipeline_cache;
    svc.transient_cmd_pool = use_isolated_entry ? leased_entry->transient_cmd_pool : impl_->cmd_pool;
    svc.transient_cmd_pool_mutex = use_isolated_entry ? &leased_entry->cmd_pool_mutex : &impl_->cmd_pool_mutex;
    svc.vk = use_isolated_entry ? &leased_entry->vk : &impl_->vk;
    svc.memory_properties = impl_->memory_properties;
    svc.device_local_type_index = impl_->device_local_type_index;
    svc.host_coherent_type_index = impl_->host_coherent_type_index;
    svc.device_local_type_mask = impl_->device_local_type_mask;
    svc.host_coherent_type_mask = impl_->host_coherent_type_mask;
    svc.non_coherent_atom_size = impl_->non_coherent_atom_size;
    svc.max_buffer_size = impl_->max_buffer_size;
    svc.device_limits = impl_->device_limits;
    svc.has_device_limits = impl_->has_device_limits;
    svc.subgroup_supported_operations = impl_->subgroup_supported_operations;
    svc.host_native_etc2 = impl_->host_native_etc2;
    svc.host_native_astc_ldr = impl_->host_native_astc_ldr;
    svc.timeline_semaphore_enabled = impl_->timeline_semaphore_enabled;
    svc.dynamic_rendering_enabled = impl_->dynamic_rendering_enabled;
    svc.imageless_framebuffer_enabled = impl_->imageless_framebuffer_enabled;
    svc.inline_uniform_block_enabled = impl_->inline_uniform_block_enabled;
    svc.extended_dynamic_state_enabled = impl_->extended_dynamic_state_enabled;
    svc.extended_dynamic_state2_enabled = impl_->extended_dynamic_state2_enabled;
    svc.bda_enabled = use_isolated_entry ? leased_entry->bda_enabled : impl_->bda_enabled;
    svc.subgroup_size_control_enabled = impl_->subgroup_size_control_enabled;
    svc.compute_full_subgroups_enabled = impl_->compute_full_subgroups_enabled;
    svc.vkGetBufferDeviceAddress =
        use_isolated_entry ? leased_entry->vkGetBufferDeviceAddress : impl_->vkGetBufferDeviceAddress;
    svc.device_lease_keepalive = std::move(lease_keepalive);
    svc.device_pending_retirements =
        (leased_entry != nullptr) ? &leased_entry->pending_retirements : nullptr;
    svc.ui_device = ui_device_.Get();
    svc.compute_context = compute_context_.Get();
    svc.transcoder = transcoder_.get();
    svc.transcoder_mutex = &impl_->transcoder_mutex;
    svc.angle_backend = angle_backend;
    svc.sync_thread = use_isolated_entry ? leased_entry->sync_thread.get() : impl_->sync_thread.get();
    svc.queue_mutex = use_isolated_entry ? &leased_entry->queue_mutex : &impl_->queue_mutex;
    svc.live_vk_handles = &live_vk_handles_;
    svc.next_sync_serial = &next_serial_;
    svc.vk_submissions_count = &vk_submissions_count_;
    svc.async_pipeline_compiles = &async_pipeline_compiles_;
    svc.on_pipelines_compiled = [this](uint64_t newly_compiled) noexcept {
        if (newly_compiled == 0ULL || !impl_ || impl_->shut_down.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard pc_lock(impl_->pipeline_cache_mutex);
        if (impl_->shut_down.load(std::memory_order_acquire)) {
            return;
        }
        impl_->pipelines_since_last_save += newly_compiled;
        if (impl_->pipelines_since_last_save < impl_->periodic_save_threshold) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const bool elapsed_ok =
            (impl_->periodic_save_min_interval_ms == 0u) ||
            (impl_->last_periodic_save_at == std::chrono::steady_clock::time_point{}) ||
            ((now - impl_->last_periodic_save_at) >=
             std::chrono::milliseconds(impl_->periodic_save_min_interval_ms));
        if (!elapsed_ok) {
            return;
        }
        if (impl_->save_pipeline_cache_locked(pipeline_cache_bytes_)) {
            impl_->pipelines_since_last_save = 0ULL;
            impl_->last_periodic_save_at = now;
        }
    };
    svc.host_caps = impl_->host_caps;
    svc.session_registry = impl_->session_registry;
    svc.principal = principal;
    auto decoder = std::make_unique<VulkanWireDecoder>(std::move(svc));
    if (impl_->session_registry && !decoder->resource_table().is_registered()) {
        return nullptr;
    }
    return decoder;
}

bool VulkanBackend::save_pipeline_cache() noexcept {
    if (!impl_ || impl_->shut_down.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard pc_lock(impl_->pipeline_cache_mutex);
    return impl_->save_pipeline_cache_locked(pipeline_cache_bytes_);
}

void VulkanBackend::set_periodic_cache_save_policy_for_testing(
    uint64_t pipeline_threshold,
    uint32_t min_interval_ms) noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard pc_lock(impl_->pipeline_cache_mutex);
    impl_->periodic_save_threshold = std::max<uint64_t>(1ULL, pipeline_threshold);
    impl_->periodic_save_min_interval_ms = min_interval_ms;
}

bool VulkanBackend::wait_for_completed_serial(uint64_t serial, uint32_t timeout_ms) const noexcept {
    return impl_ && impl_->sync_thread && impl_->sync_thread->wait_for_serial(serial, timeout_ms);
}

uint64_t VulkanBackend::completed_serial() const noexcept {
    return (impl_ && impl_->sync_thread) ? impl_->sync_thread->completed_serial() : 0ULL;
}

size_t VulkanBackend::active_color_buffer_count() const noexcept {
    if (!impl_) {
        return 0u;
    }
    std::lock_guard lock(impl_->cb_mutex);
    return impl_->color_buffers.size();
}

uint32_t VulkanBackend::active_app_uid_device_count() const noexcept {
    return (impl_ && impl_->device_pool) ? impl_->device_pool->active_app_uid_device_count() : 0u;
}

uint64_t VulkanBackend::uid_vram_bytes(uint32_t uid) const noexcept {
    uint64_t bytes = 0ULL;
    if (impl_ && impl_->session_registry) {
        bytes += impl_->session_registry->uid_memory_bytes(uid);
    }
    if (impl_ && impl_->device_pool) {
        bytes += impl_->device_pool->uid_vram_bytes(uid);
    }
    return bytes;
}

std::string VulkanBackend::renderer_label() const {
    const uint32_t major = VK_API_VERSION_MAJOR(api_version_);
    const uint32_t minor = VK_API_VERSION_MINOR(api_version_);
    char buf[256];
    std::snprintf(
        buf,
        sizeof(buf),
        "Native Vulkan %u.%u (%s)",
        major,
        minor,
        device_name_.empty() ? "Unknown GPU" : device_name_.c_str());
    return std::string(buf);
}

} // namespace qiv::gfx
