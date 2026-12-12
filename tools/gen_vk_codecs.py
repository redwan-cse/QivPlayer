#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Generates Vulkan 1.3 + Android/Win32 interop wire opcodes, packet validator,
POD scalar command codecs, and dynamic dispatch loader directly from Khronos
Vulkan vk.xml (zero hand-written opcode tables or command serializers)."""

from __future__ import annotations

import argparse
import pathlib
import sys
import xml.etree.ElementTree as ET

QIV_VK_OP_BASE = 20000
QIV_VK_OP_EXT_BASE = 29000
QIV_VK_WIRE_PROTOCOL_VERSION = 2
MAX_VK_PACKET_BYTES = 64 * 1024 * 1024

QIV_VK_HELPER_OPS = [
    "QIV_QUERY_HOST_CAPS",
    "QIV_MEMORY_UPLOAD",
    "QIV_MEMORY_DOWNLOAD",
    "QIV_CMD_BUFFER_BLOB",
    "QIV_BIND_ANDROID_COLOR_BUFFER",
    "QIV_SIGNAL_RELEASE_ANDROID_IMAGE",
    "QIV_ACQUIRE_ANDROID_IMAGE",
]

CORE_FEATURES = {
    "VK_VERSION_1_0",
    "VK_VERSION_1_1",
    "VK_VERSION_1_2",
    "VK_VERSION_1_3",
    "VK_BASE_VERSION_1_0",
    "VK_COMPUTE_VERSION_1_0",
    "VK_GRAPHICS_VERSION_1_0",
    "VK_BASE_VERSION_1_1",
    "VK_COMPUTE_VERSION_1_1",
    "VK_GRAPHICS_VERSION_1_1",
    "VK_BASE_VERSION_1_2",
    "VK_COMPUTE_VERSION_1_2",
    "VK_GRAPHICS_VERSION_1_2",
    "VK_BASE_VERSION_1_3",
    "VK_COMPUTE_VERSION_1_3",
    "VK_GRAPHICS_VERSION_1_3",
}

LEGACY_ALLOWED_EXTENSIONS = {
    "VK_KHR_swapchain",
    "VK_KHR_timeline_semaphore",
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_win32",
    "VK_KHR_win32_keyed_mutex",
    "VK_ANDROID_native_buffer",
}

ALLOWED_EXTENSIONS = LEGACY_ALLOWED_EXTENSIONS | {
    "VK_KHR_synchronization2",
    "VK_KHR_dynamic_rendering",
    "VK_KHR_create_renderpass2",
    "VK_KHR_copy_commands2",
    "VK_KHR_descriptor_update_template",
    "VK_KHR_bind_memory2",
    "VK_KHR_get_memory_requirements2",
    "VK_KHR_dedicated_allocation",
    "VK_KHR_imageless_framebuffer",
    "VK_KHR_maintenance1",
    "VK_KHR_maintenance2",
    "VK_KHR_maintenance3",
    "VK_KHR_maintenance4",
    "VK_KHR_shader_float16_int8",
    "VK_KHR_draw_indirect_count",
    "VK_EXT_inline_uniform_block",
    "VK_EXT_extended_dynamic_state",
    "VK_EXT_extended_dynamic_state2",
}

INSTANCE_DISPATCH_CMDS = [
    "vkDestroyInstance",
    "vkEnumeratePhysicalDevices",
    "vkGetPhysicalDeviceProperties",
    "vkGetPhysicalDeviceProperties2",
    "vkGetPhysicalDeviceFeatures",
    "vkGetPhysicalDeviceFeatures2",
    "vkGetPhysicalDeviceFormatProperties",
    "vkGetPhysicalDeviceFormatProperties2",
    "vkGetPhysicalDeviceImageFormatProperties",
    "vkGetPhysicalDeviceImageFormatProperties2",
    "vkGetPhysicalDeviceQueueFamilyProperties",
    "vkGetPhysicalDeviceQueueFamilyProperties2",
    "vkGetPhysicalDeviceMemoryProperties",
    "vkGetPhysicalDeviceMemoryProperties2",
    "vkEnumerateDeviceExtensionProperties",
    "vkCreateDevice",
    "vkGetDeviceProcAddr",
]

REQUIRED_DEVICE_DISPATCH_CMDS = [
    "vkDestroyDevice",
    "vkGetDeviceQueue",
    "vkDeviceWaitIdle",
    "vkQueueWaitIdle",
    "vkQueueSubmit",
    "vkGetMemoryWin32HandlePropertiesKHR",
    "vkAllocateMemory",
    "vkFreeMemory",
    "vkMapMemory",
    "vkUnmapMemory",
    "vkFlushMappedMemoryRanges",
    "vkInvalidateMappedMemoryRanges",
    "vkCreateBuffer",
    "vkDestroyBuffer",
    "vkGetBufferMemoryRequirements",
    "vkBindBufferMemory",
    "vkCreateBufferView",
    "vkDestroyBufferView",
    "vkCreateImage",
    "vkDestroyImage",
    "vkGetImageMemoryRequirements",
    "vkGetImageSubresourceLayout",
    "vkBindImageMemory",
    "vkCreateImageView",
    "vkDestroyImageView",
    "vkCreateSampler",
    "vkDestroySampler",
    "vkCreateShaderModule",
    "vkDestroyShaderModule",
    "vkCreatePipelineCache",
    "vkDestroyPipelineCache",
    "vkGetPipelineCacheData",
    "vkMergePipelineCaches",
    "vkCreateGraphicsPipelines",
    "vkCreateComputePipelines",
    "vkDestroyPipeline",
    "vkCreatePipelineLayout",
    "vkDestroyPipelineLayout",
    "vkCreateDescriptorSetLayout",
    "vkDestroyDescriptorSetLayout",
    "vkCreateDescriptorPool",
    "vkDestroyDescriptorPool",
    "vkResetDescriptorPool",
    "vkAllocateDescriptorSets",
    "vkFreeDescriptorSets",
    "vkUpdateDescriptorSets",
    "vkCreateRenderPass",
    "vkDestroyRenderPass",
    "vkCreateFramebuffer",
    "vkDestroyFramebuffer",
    "vkCreateCommandPool",
    "vkDestroyCommandPool",
    "vkResetCommandPool",
    "vkAllocateCommandBuffers",
    "vkFreeCommandBuffers",
    "vkBeginCommandBuffer",
    "vkEndCommandBuffer",
    "vkResetCommandBuffer",
    "vkCreateFence",
    "vkDestroyFence",
    "vkWaitForFences",
    "vkResetFences",
    "vkGetFenceStatus",
    "vkCreateSemaphore",
    "vkDestroySemaphore",
    "vkCreateEvent",
    "vkDestroyEvent",
    "vkGetEventStatus",
    "vkSetEvent",
    "vkResetEvent",
    "vkCreateQueryPool",
    "vkDestroyQueryPool",
    "vkGetQueryPoolResults",
    "vkCmdBindPipeline",
    "vkCmdSetViewport",
    "vkCmdSetScissor",
    "vkCmdSetLineWidth",
    "vkCmdSetDepthBias",
    "vkCmdSetBlendConstants",
    "vkCmdSetDepthBounds",
    "vkCmdSetStencilCompareMask",
    "vkCmdSetStencilWriteMask",
    "vkCmdSetStencilReference",
    "vkCmdBindDescriptorSets",
    "vkCmdBindIndexBuffer",
    "vkCmdBindVertexBuffers",
    "vkCmdDraw",
    "vkCmdDrawIndexed",
    "vkCmdDrawIndirect",
    "vkCmdDrawIndexedIndirect",
    "vkCmdDispatch",
    "vkCmdDispatchIndirect",
    "vkCmdCopyBuffer",
    "vkCmdCopyImage",
    "vkCmdBlitImage",
    "vkCmdCopyBufferToImage",
    "vkCmdCopyImageToBuffer",
    "vkCmdUpdateBuffer",
    "vkCmdFillBuffer",
    "vkCmdClearColorImage",
    "vkCmdClearDepthStencilImage",
    "vkCmdClearAttachments",
    "vkCmdResolveImage",
    "vkCmdSetEvent",
    "vkCmdResetEvent",
    "vkCmdWaitEvents",
    "vkCmdPipelineBarrier",
    "vkCmdBeginQuery",
    "vkCmdEndQuery",
    "vkCmdResetQueryPool",
    "vkCmdWriteTimestamp",
    "vkCmdCopyQueryPoolResults",
    "vkCmdPushConstants",
    "vkCmdBeginRenderPass",
    "vkCmdNextSubpass",
    "vkCmdEndRenderPass",
    "vkCmdExecuteCommands",
]

OPTIONAL_DEVICE_DISPATCH_CMDS = [
    "vkGetMemoryWin32HandleKHR",
    "vkGetDeviceQueue2",
    "vkTrimCommandPool",
    "vkTrimCommandPoolKHR",
    "vkBindBufferMemory2",
    "vkBindBufferMemory2KHR",
    "vkBindImageMemory2",
    "vkBindImageMemory2KHR",
    "vkGetBufferMemoryRequirements2",
    "vkGetBufferMemoryRequirements2KHR",
    "vkGetImageMemoryRequirements2",
    "vkGetImageMemoryRequirements2KHR",
    "vkGetDescriptorSetLayoutSupport",
    "vkGetDescriptorSetLayoutSupportKHR",
    "vkGetDeviceBufferMemoryRequirements",
    "vkGetDeviceBufferMemoryRequirementsKHR",
    "vkGetDeviceImageMemoryRequirements",
    "vkGetDeviceImageMemoryRequirementsKHR",
    "vkCreateDescriptorUpdateTemplate",
    "vkCreateDescriptorUpdateTemplateKHR",
    "vkDestroyDescriptorUpdateTemplate",
    "vkDestroyDescriptorUpdateTemplateKHR",
    "vkUpdateDescriptorSetWithTemplate",
    "vkUpdateDescriptorSetWithTemplateKHR",
    "vkGetSemaphoreCounterValue",
    "vkGetSemaphoreCounterValueKHR",
    "vkWaitSemaphores",
    "vkWaitSemaphoresKHR",
    "vkSignalSemaphore",
    "vkSignalSemaphoreKHR",
    "vkResetQueryPool",
    "vkCreateRenderPass2",
    "vkCreateRenderPass2KHR",
    "vkCmdBeginRenderPass2",
    "vkCmdBeginRenderPass2KHR",
    "vkCmdNextSubpass2",
    "vkCmdNextSubpass2KHR",
    "vkCmdEndRenderPass2",
    "vkCmdEndRenderPass2KHR",
    "vkCmdDrawIndirectCount",
    "vkCmdDrawIndirectCountKHR",
    "vkCmdDrawIndexedIndirectCount",
    "vkCmdDrawIndexedIndirectCountKHR",
    "vkCmdBeginRendering",
    "vkCmdBeginRenderingKHR",
    "vkCmdEndRendering",
    "vkCmdEndRenderingKHR",
    "vkCmdPipelineBarrier2",
    "vkCmdPipelineBarrier2KHR",
    "vkQueueSubmit2",
    "vkQueueSubmit2KHR",
    "vkCmdWriteTimestamp2",
    "vkCmdWriteTimestamp2KHR",
    "vkCmdSetEvent2",
    "vkCmdSetEvent2KHR",
    "vkCmdResetEvent2",
    "vkCmdResetEvent2KHR",
    "vkCmdWaitEvents2",
    "vkCmdWaitEvents2KHR",
    "vkCmdCopyBuffer2",
    "vkCmdCopyBuffer2KHR",
    "vkCmdCopyImage2",
    "vkCmdCopyImage2KHR",
    "vkCmdCopyBufferToImage2",
    "vkCmdCopyBufferToImage2KHR",
    "vkCmdCopyImageToBuffer2",
    "vkCmdCopyImageToBuffer2KHR",
    "vkCmdBlitImage2",
    "vkCmdBlitImage2KHR",
    "vkCmdResolveImage2",
    "vkCmdResolveImage2KHR",
    "vkCmdSetCullMode",
    "vkCmdSetCullModeEXT",
    "vkCmdSetFrontFace",
    "vkCmdSetFrontFaceEXT",
    "vkCmdSetPrimitiveTopology",
    "vkCmdSetPrimitiveTopologyEXT",
    "vkCmdSetViewportWithCount",
    "vkCmdSetViewportWithCountEXT",
    "vkCmdSetScissorWithCount",
    "vkCmdSetScissorWithCountEXT",
    "vkCmdBindVertexBuffers2",
    "vkCmdBindVertexBuffers2EXT",
    "vkCmdSetDepthTestEnable",
    "vkCmdSetDepthTestEnableEXT",
    "vkCmdSetDepthWriteEnable",
    "vkCmdSetDepthWriteEnableEXT",
    "vkCmdSetDepthCompareOp",
    "vkCmdSetDepthCompareOpEXT",
    "vkCmdSetDepthBoundsTestEnable",
    "vkCmdSetDepthBoundsTestEnableEXT",
    "vkCmdSetStencilTestEnable",
    "vkCmdSetStencilTestEnableEXT",
    "vkCmdSetStencilOp",
    "vkCmdSetStencilOpEXT",
    "vkCmdSetRasterizerDiscardEnable",
    "vkCmdSetRasterizerDiscardEnableEXT",
    "vkCmdSetDepthBiasEnable",
    "vkCmdSetDepthBiasEnableEXT",
    "vkCmdSetPrimitiveRestartEnable",
    "vkCmdSetPrimitiveRestartEnableEXT",
    "vkCmdDispatchBase",
    "vkCmdDispatchBaseKHR",
    "vkCmdSetDeviceMask",
    "vkCmdSetDeviceMaskKHR",
]

POD_CMD_NAMES = [
    "vkCmdDraw",
    "vkCmdDrawIndexed",
    "vkCmdDispatch",
    "vkCmdSetLineWidth",
    "vkCmdSetDepthBias",
    "vkCmdSetDepthBounds",
    "vkCmdSetStencilCompareMask",
    "vkCmdSetStencilWriteMask",
    "vkCmdSetStencilReference",
    "vkCmdSetCullMode",
    "vkCmdSetFrontFace",
    "vkCmdSetPrimitiveTopology",
    "vkCmdSetDepthTestEnable",
    "vkCmdSetDepthWriteEnable",
    "vkCmdSetDepthCompareOp",
    "vkCmdSetDepthBoundsTestEnable",
    "vkCmdSetStencilTestEnable",
    "vkCmdSetStencilOp",
    "vkCmdSetRasterizerDiscardEnable",
    "vkCmdSetDepthBiasEnable",
    "vkCmdSetPrimitiveRestartEnable",
    "vkCmdBindIndexBuffer",
    "vkCmdDrawIndirect",
    "vkCmdDrawIndexedIndirect",
    "vkCmdDrawIndirectCount",
    "vkCmdDrawIndexedIndirectCount",
    "vkCmdDispatchIndirect",
    "vkCmdFillBuffer",
    "vkCmdBeginQuery",
    "vkCmdEndQuery",
    "vkCmdResetQueryPool",
    "vkCmdWriteTimestamp",
]


def parse_vk_registry(
    vk_xml_path: pathlib.Path,
) -> tuple[list[str], dict[str, list[tuple[str, str]]], dict[str, str], dict[str, str]]:
    tree = ET.parse(vk_xml_path)
    root = tree.getroot()

    platform_protects: dict[str, str] = {}
    for plat in root.findall("./platforms/platform"):
        pname = plat.attrib.get("name", "")
        protect = plat.attrib.get("protect", "")
        if pname and protect:
            platform_protects[pname] = protect

    type_categories: dict[str, str] = {}
    for t in root.findall("./types/type"):
        tname = t.attrib.get("name")
        if not tname:
            name_el = t.find("name")
            if name_el is not None and name_el.text:
                tname = name_el.text.strip()
        if tname:
            type_categories[tname] = t.attrib.get("category", "")
    # Enums defined under <enums>
    for e in root.findall("./enums"):
        ename = e.attrib.get("name")
        if ename and ename not in type_categories:
            type_categories[ename] = "enum"

    defined_cmds: set[str] = set()
    cmd_params: dict[str, list[tuple[str, str]]] = {}
    cmd_aliases: dict[str, str] = {}

    for cmd in root.findall("./commands/command"):
        alias = cmd.attrib.get("alias")
        name = cmd.attrib.get("name")
        if alias and name:
            defined_cmds.add(name)
            cmd_aliases[name] = alias
            continue
        proto = cmd.find("proto")
        if proto is not None:
            name_el = proto.find("name")
            if name_el is not None and name_el.text:
                cname = name_el.text.strip()
                defined_cmds.add(cname)
                params: list[tuple[str, str]] = []
                for param in cmd.findall("param"):
                    full_text = "".join(param.itertext())
                    if "*" in full_text or "[" in full_text:
                        params.append(("__POINTER__", ""))
                        continue
                    ptype_el = param.find("type")
                    pname_el = param.find("name")
                    if ptype_el is not None and ptype_el.text and pname_el is not None and pname_el.text:
                        params.append((ptype_el.text.strip(), pname_el.text.strip()))
                cmd_params[cname] = params

    selected: list[str] = []
    seen: set[str] = set()

    def add_cmd(name: str) -> None:
        if name in defined_cmds and name not in seen:
            seen.add(name)
            selected.append(name)

    for feat in root.findall("./feature"):
        if feat.attrib.get("name") in CORE_FEATURES:
            for req in feat.findall("require"):
                for c in req.findall("command"):
                    cname = c.attrib.get("name")
                    if cname:
                        add_cmd(cname)

    # First collect legacy extensions in XML order to keep existing 20000..20232 IDs stable.
    for ext in root.findall("./extensions/extension"):
        if ext.attrib.get("name") in LEGACY_ALLOWED_EXTENSIONS:
            for req in ext.findall("require"):
                for c in req.findall("command"):
                    cname = c.attrib.get("name")
                    if cname:
                        add_cmd(cname)

    # Ensure Android Gralloc interop entrypoints are always assigned stable opcodes.
    for extra in (
        "vkGetSwapchainGrallocUsageANDROID",
        "vkAcquireImageANDROID",
        "vkQueueSignalReleaseImageANDROID",
        "vkGetSwapchainGrallocUsage2ANDROID",
    ):
        if extra not in seen:
            seen.add(extra)
            selected.append(extra)

    # Then append commands from newly added Vulkan 1.2/1.3 & KHR/EXT extensions.
    new_extensions = ALLOWED_EXTENSIONS - LEGACY_ALLOWED_EXTENSIONS
    for ext in root.findall("./extensions/extension"):
        if ext.attrib.get("name") in new_extensions:
            for req in ext.findall("require"):
                for c in req.findall("command"):
                    cname = c.attrib.get("name")
                    if cname:
                        add_cmd(cname)

    cmd_protects: dict[str, str] = {}
    unprotected_cmds: set[str] = set()
    for feat in root.findall("./feature"):
        for req in feat.findall("require"):
            for c in req.findall("command"):
                cname = c.attrib.get("name")
                if cname:
                    unprotected_cmds.add(cname)
    for ext in root.findall("./extensions/extension"):
        plat = ext.attrib.get("platform", "")
        protect = platform_protects.get(plat, "")
        for req in ext.findall("require"):
            for c in req.findall("command"):
                cname = c.attrib.get("name")
                if not cname:
                    continue
                if protect:
                    cmd_protects.setdefault(cname, protect)
                else:
                    unprotected_cmds.add(cname)
    for cname in unprotected_cmds:
        cmd_protects.pop(cname, None)

    return selected, cmd_params, type_categories, cmd_protects


def compute_opcode_table_hash(commands: list[str]) -> int:
    # Deterministic 64-bit FNV-1a over every (opcode_value, symbol_name) pair so any host/guest
    # opcode table drift fails closed at QIV_VK_OP_QIV_QUERY_HOST_CAPS instead of misdecoding.
    h = 0xCBF29CE484222325
    mask = 0xFFFFFFFFFFFFFFFF
    prime = 0x100000001B3
    entries = [(QIV_VK_OP_BASE + idx, cmd) for idx, cmd in enumerate(commands)]
    entries.extend((QIV_VK_OP_EXT_BASE + idx, helper) for idx, helper in enumerate(QIV_VK_HELPER_OPS))
    for op_val, name in entries:
        token = f"{op_val}:{name}\n".encode("utf-8")
        for b in token:
            h ^= b
            h = (h * prime) & mask
    return h


def emit_opcodes_header(commands: list[str], out_path: pathlib.Path) -> None:
    opcode_hash = compute_opcode_table_hash(commands)
    lines: list[str] = [
        "/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */",
        "/* Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT. */",
        "#ifndef QIV_GENERATED_VK_QIV_OPCODES_H",
        "#define QIV_GENERATED_VK_QIV_OPCODES_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define QIV_VK_WIRE_PROTOCOL_VERSION {QIV_VK_WIRE_PROTOCOL_VERSION}u",
        f"#define QIV_VK_OPCODE_TABLE_HASH 0x{opcode_hash:016X}ULL",
        "",
        f"#define QIV_VK_OP_BASE {QIV_VK_OP_BASE}u",
        f"#define QIV_VK_OP_COUNT {len(commands)}u",
        f"#define QIV_VK_OP_LAST ({QIV_VK_OP_BASE}u + {len(commands)}u - 1u)",
        "",
        f"#define QIV_VK_OP_EXT_BASE {QIV_VK_OP_EXT_BASE}u",
        f"#define QIV_VK_OP_EXT_COUNT {len(QIV_VK_HELPER_OPS)}u",
        f"#define QIV_VK_OP_EXT_LAST ({QIV_VK_OP_EXT_BASE}u + {len(QIV_VK_HELPER_OPS)}u - 1u)",
        "",
        "enum QivVkOpcode {",
    ]
    for idx, cmd in enumerate(commands):
        lines.append(f"    QIV_VK_OP_{cmd} = {QIV_VK_OP_BASE + idx}u,")
    for idx, helper in enumerate(QIV_VK_HELPER_OPS):
        lines.append(f"    QIV_VK_OP_{helper} = {QIV_VK_OP_EXT_BASE + idx}u,")
    lines.extend([
        "};",
        "",
        "static inline int qiv_vk_opcode_is_valid(uint32_t opcode) {",
        "    return (opcode >= QIV_VK_OP_BASE && opcode <= QIV_VK_OP_LAST) ||",
        "           (opcode >= QIV_VK_OP_EXT_BASE && opcode <= QIV_VK_OP_EXT_LAST);",
        "}",
        "",
        "#endif /* QIV_GENERATED_VK_QIV_OPCODES_H */",
        "",
    ])
    out_path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


def _append_guarded_lines(
    lines: list[str],
    entries: list[tuple[str, str | None]],
) -> None:
    active_guard: str | None = None
    for line, guard in entries:
        if guard != active_guard:
            if active_guard is not None:
                lines.append(f"#endif // {active_guard}")
            if guard is not None:
                lines.append(f"#ifdef {guard}")
            active_guard = guard
        lines.append(line)
    if active_guard is not None:
        lines.append(f"#endif // {active_guard}")


def emit_dispatch_header(cmd_protects: dict[str, str], out_path: pathlib.Path) -> None:
    lines: list[str] = [
        "// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0",
        "// Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT.",
        "#ifdef VULKAN_H_",
        "#ifndef QIV_GENERATED_VK_QIV_DISPATCH_HPP",
        "#define QIV_GENERATED_VK_QIV_DISPATCH_HPP",
        "",
        "namespace qiv::gfx {",
        "#ifdef VK_USE_PLATFORM_WIN32_KHR",
        "inline namespace vk_win32_abi {",
        "#else",
        "inline namespace vk_portable_abi {",
        "#endif // VK_USE_PLATFORM_WIN32_KHR",
        "",
        "struct QivVkDispatchTable {",
        "    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;",
        "    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;",
        "    PFN_vkCreateInstance vkCreateInstance = nullptr;",
    ]
    member_entries: list[tuple[str, str | None]] = []
    for cmd in INSTANCE_DISPATCH_CMDS + REQUIRED_DEVICE_DISPATCH_CMDS + OPTIONAL_DEVICE_DISPATCH_CMDS:
        member_entries.append((f"    PFN_{cmd} {cmd} = nullptr;", cmd_protects.get(cmd)))
    _append_guarded_lines(lines, member_entries)

    lines.extend([
        "",
        "    [[nodiscard]] bool load_instance(VkInstance inst) noexcept {",
        "        if (vkGetInstanceProcAddr == nullptr || inst == VK_NULL_HANDLE) {",
        "            return false;",
        "        }",
        "        bool ok = true;",
    ])
    inst_entries: list[tuple[str, str | None]] = []
    for cmd in INSTANCE_DISPATCH_CMDS:
        inst_entries.append((
            f"        {cmd} = reinterpret_cast<PFN_{cmd}>(vkGetInstanceProcAddr(inst, \"{cmd}\")); ok &= ({cmd} != nullptr);",
            cmd_protects.get(cmd),
        ))
    _append_guarded_lines(lines, inst_entries)
    lines.extend([
        "        return ok;",
        "    }",
        "",
        "    [[nodiscard]] bool load_device(VkDevice dev) noexcept {",
        "        if (vkGetDeviceProcAddr == nullptr || dev == VK_NULL_HANDLE) {",
        "            return false;",
        "        }",
        "        bool ok = true;",
    ])
    dev_entries: list[tuple[str, str | None]] = []
    for cmd in REQUIRED_DEVICE_DISPATCH_CMDS:
        dev_entries.append((
            f"        {cmd} = reinterpret_cast<PFN_{cmd}>(vkGetDeviceProcAddr(dev, \"{cmd}\")); ok &= ({cmd} != nullptr);",
            cmd_protects.get(cmd),
        ))
    for cmd in OPTIONAL_DEVICE_DISPATCH_CMDS:
        dev_entries.append((
            f"        {cmd} = reinterpret_cast<PFN_{cmd}>(vkGetDeviceProcAddr(dev, \"{cmd}\"));",
            cmd_protects.get(cmd),
        ))
    _append_guarded_lines(lines, dev_entries)
    lines.extend([
        "        return ok;",
        "    }",
        "};",
        "",
        "} // inline namespace",
        "} // namespace qiv::gfx",
        "",
        "#endif // QIV_GENERATED_VK_QIV_DISPATCH_HPP",
        "#endif // VULKAN_H_",
        "",
    ])
    out_path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


def emit_wire_header(out_path: pathlib.Path) -> None:
    lines: list[str] = [
        "// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0",
        "// Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT.",
        "#pragma once",
        "",
        '#include "vk_qiv_opcodes.h"',
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <cstring>",
        "",
        "struct QivVkPacketHeader {",
        "    uint32_t opcode;",
        "    uint32_t packet_len;",
        "    uint64_t sync_id;",
        "};",
        "",
        "static_assert(sizeof(QivVkPacketHeader) == 16u, \"QivVkPacketHeader must be 16 bytes\");",
        "",
        "namespace qiv::gfx {",
        "",
        f"inline constexpr uint32_t kMaxVkPacketBytes = {MAX_VK_PACKET_BYTES}u;",
        "",
        "[[nodiscard]] inline bool validate_vk_packet_header(",
        "    const uint8_t* buf,",
        "    size_t len,",
        "    QivVkPacketHeader& out) noexcept {",
        "    if (buf == nullptr || len < sizeof(QivVkPacketHeader)) {",
        "        return false;",
        "    }",
        "    std::memcpy(&out, buf, sizeof(out));",
        "    if (!qiv_vk_opcode_is_valid(out.opcode)) {",
        "        return false;",
        "    }",
        "    if (out.packet_len < sizeof(QivVkPacketHeader) ||",
        "        out.packet_len > kMaxVkPacketBytes ||",
        "        out.packet_len > len) {",
        "        return false;",
        "    }",
        "    return true;",
        "}",
        "",
        "} // namespace qiv::gfx",
        "",
        "#ifdef VULKAN_H_",
        '#include "vk_qiv_dispatch.hpp"',
        "#endif // VULKAN_H_",
        "",
    ]
    out_path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


def map_vk_scalar_type(vk_type: str, type_categories: dict[str, str]) -> tuple[str, int, int, str, bool]:
    """Maps a scalar/handle Vulkan type from vk.xml to (cpp_type, size, align, zero_init, is_float)."""
    if vk_type == "uint32_t" or vk_type == "VkBool32":
        return ("uint32_t", 4, 4, "0u", False)
    if vk_type == "int32_t":
        return ("int32_t", 4, 4, "0", False)
    if vk_type == "uint64_t" or vk_type == "VkDeviceSize":
        return ("uint64_t", 8, 8, "0ULL", False)
    if vk_type == "int64_t":
        return ("int64_t", 8, 8, "0LL", False)
    if vk_type == "float":
        return ("float", 4, 4, "0.0f", True)
    cat = type_categories.get(vk_type, "")
    if cat == "handle":
        return ("uint64_t", 8, 8, "0ULL", False)
    if cat in ("enum", "bitmask"):
        return ("uint32_t", 4, 4, "0u", False)
    raise ValueError(f"Unsupported non-POD or unknown Vulkan param type '{vk_type}' (category='{cat}')")


def emit_pod_codecs_header(
    cmd_params: dict[str, list[tuple[str, str]]],
    type_categories: dict[str, str],
    out_path: pathlib.Path,
) -> None:
    lines: list[str] = [
        "// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0",
        "// Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT.",
        "#pragma once",
        "",
        "#include <cstdint>",
        "#include <type_traits>",
        "",
    ]

    for cname in POD_CMD_NAMES:
        if cname not in cmd_params:
            raise RuntimeError(f"POD command '{cname}' missing from vk.xml")
        params = cmd_params[cname]
        if not params or params[0][0] != "VkCommandBuffer":
            raise RuntimeError(f"POD command '{cname}' does not begin with VkCommandBuffer")

        struct_name = "QivVkPod" + cname[2:]  # strip "vk" -> QivVkPodCmd...
        fields: list[tuple[str, str, str]] = []
        offset = 0
        max_align = 4
        pad_idx = 0
        has_float = False

        for vk_type, pname in params[1:]:
            if vk_type == "__POINTER__":
                raise RuntimeError(f"POD command '{cname}' contains pointer/array param")
            cpp_type, sz, align, zero_init, is_flt = map_vk_scalar_type(vk_type, type_categories)
            has_float = has_float or is_flt
            if align > max_align:
                max_align = align
            aligned_off = (offset + align - 1) & ~(align - 1)
            gap = aligned_off - offset
            while gap >= 4:
                fields.append(("uint32_t", f"_pad{pad_idx}", "0u"))
                pad_idx += 1
                gap -= 4
                offset += 4
            if gap != 0:
                raise RuntimeError(f"Unexpected sub-4-byte alignment gap in {cname}")
            fields.append((cpp_type, pname, zero_init))
            offset += sz

        final_size = (offset + max_align - 1) & ~(max_align - 1)
        tail_gap = final_size - offset
        while tail_gap >= 4:
            fields.append(("uint32_t", f"_pad{pad_idx}", "0u"))
            pad_idx += 1
            tail_gap -= 4
            offset += 4
        if tail_gap != 0:
            raise RuntimeError(f"Unexpected sub-4-byte tail alignment gap in {cname}")

        lines.append(f"struct {struct_name} {{")
        for ftype, fname, finit in fields:
            lines.append(f"    {ftype} {fname} = {finit};")
        lines.append("};")
        lines.append(
            f'static_assert(sizeof({struct_name}) == {final_size}u, "{struct_name} size mismatch");'
        )
        lines.append(
            f'static_assert(std::is_trivially_copyable_v<{struct_name}>, "{struct_name} must be trivially copyable");'
        )
        lines.append(
            f'static_assert(std::is_standard_layout_v<{struct_name}>, "{struct_name} must be standard layout");'
        )
        if not has_float:
            lines.append(
                f'static_assert(std::has_unique_object_representations_v<{struct_name}>, "{struct_name} must have zero padding");'
            )
        lines.append("")

    lines.append("namespace qiv::gfx {")
    for cname in POD_CMD_NAMES:
        struct_name = "QivVkPod" + cname[2:]
        lines.append(f"using {struct_name} = ::{struct_name};")
    lines.append("} // namespace qiv::gfx")
    lines.append("")

    out_path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Generate QivPlayer Vulkan wire opcodes, POD codecs & dispatch from vk.xml"
    )
    parser.add_argument("--vk-xml", required=True, type=pathlib.Path)
    parser.add_argument("--out-dir", required=True, type=pathlib.Path)
    args = parser.parse_args()

    if not args.vk_xml.is_file():
        print(f"ERROR: vk.xml not found at {args.vk_xml}", file=sys.stderr)
        return 1

    commands, cmd_params, type_categories, cmd_protects = parse_vk_registry(args.vk_xml)
    if len(commands) < 100:
        print(f"ERROR: parsed only {len(commands)} Vulkan commands from {args.vk_xml}", file=sys.stderr)
        return 1

    args.out_dir.mkdir(parents=True, exist_ok=True)
    emit_opcodes_header(commands, args.out_dir / "vk_qiv_opcodes.h")
    emit_dispatch_header(cmd_protects, args.out_dir / "vk_qiv_dispatch.hpp")
    emit_wire_header(args.out_dir / "vk_qiv_wire.hpp")
    emit_pod_codecs_header(cmd_params, type_categories, args.out_dir / "vk_qiv_pod_codecs.hpp")
    print(
        f"[QivPlayer VkCodegen] Generated {len(commands)} core/ext + {len(QIV_VK_HELPER_OPS)} helper opcodes, "
        f"{len(POD_CMD_NAMES)} POD codecs, and dispatch into {args.out_dir}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
