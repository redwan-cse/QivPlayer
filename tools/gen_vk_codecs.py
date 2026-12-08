#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Generates Vulkan 1.3 + Android/Win32 interop wire opcodes, packet validator,
and dynamic dispatch loader directly from Khronos Vulkan vk.xml (zero hand-written
opcode tables or command serializers)."""

from __future__ import annotations

import argparse
import pathlib
import sys
import xml.etree.ElementTree as ET

QIV_VK_OP_BASE = 20000
MAX_VK_PACKET_BYTES = 64 * 1024 * 1024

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

ALLOWED_EXTENSIONS = {
    "VK_KHR_swapchain",
    "VK_KHR_timeline_semaphore",
    "VK_KHR_external_memory",
    "VK_KHR_external_memory_win32",
    "VK_KHR_win32_keyed_mutex",
    "VK_ANDROID_native_buffer",
}

INSTANCE_DISPATCH_CMDS = [
    "vkDestroyInstance",
    "vkEnumeratePhysicalDevices",
    "vkGetPhysicalDeviceProperties2",
    "vkGetPhysicalDeviceQueueFamilyProperties",
    "vkGetPhysicalDeviceMemoryProperties",
    "vkEnumerateDeviceExtensionProperties",
    "vkCreateDevice",
    "vkGetDeviceProcAddr",
]

DEVICE_DISPATCH_CMDS = [
    "vkDestroyDevice",
    "vkGetDeviceQueue",
    "vkDeviceWaitIdle",
    "vkGetMemoryWin32HandlePropertiesKHR",
    "vkCreateImage",
    "vkDestroyImage",
    "vkGetImageMemoryRequirements",
    "vkAllocateMemory",
    "vkFreeMemory",
    "vkBindImageMemory",
    "vkCreateImageView",
    "vkDestroyImageView",
    "vkCreateRenderPass",
    "vkDestroyRenderPass",
    "vkCreateFramebuffer",
    "vkDestroyFramebuffer",
    "vkCreateCommandPool",
    "vkDestroyCommandPool",
    "vkAllocateCommandBuffers",
    "vkFreeCommandBuffers",
    "vkBeginCommandBuffer",
    "vkEndCommandBuffer",
    "vkCmdPipelineBarrier",
    "vkCmdBeginRenderPass",
    "vkCmdEndRenderPass",
    "vkCmdClearAttachments",
    "vkCreateFence",
    "vkDestroyFence",
    "vkWaitForFences",
    "vkResetFences",
    "vkQueueSubmit",
]


def parse_vk_commands(vk_xml_path: pathlib.Path) -> list[str]:
    tree = ET.parse(vk_xml_path)
    root = tree.getroot()

    defined_cmds: set[str] = set()
    for cmd in root.findall("./commands/command"):
        alias = cmd.attrib.get("alias")
        name = cmd.attrib.get("name")
        if alias and name:
            defined_cmds.add(name)
            continue
        proto = cmd.find("proto")
        if proto is not None:
            name_el = proto.find("name")
            if name_el is not None and name_el.text:
                defined_cmds.add(name_el.text.strip())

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

    for ext in root.findall("./extensions/extension"):
        if ext.attrib.get("name") in ALLOWED_EXTENSIONS:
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

    return selected


def emit_opcodes_header(commands: list[str], out_path: pathlib.Path) -> None:
    lines: list[str] = [
        "/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */",
        "/* Auto-generated from Khronos vk.xml by tools/gen_vk_codecs.py — DO NOT HAND-EDIT. */",
        "#ifndef QIV_GENERATED_VK_QIV_OPCODES_H",
        "#define QIV_GENERATED_VK_QIV_OPCODES_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define QIV_VK_OP_BASE {QIV_VK_OP_BASE}u",
        f"#define QIV_VK_OP_COUNT {len(commands)}u",
        f"#define QIV_VK_OP_LAST ({QIV_VK_OP_BASE}u + {len(commands)}u - 1u)",
        "",
        "enum QivVkOpcode {",
    ]
    for idx, cmd in enumerate(commands):
        lines.append(f"    QIV_VK_OP_{cmd} = {QIV_VK_OP_BASE + idx}u,")
    lines.extend([
        "};",
        "",
        "static inline int qiv_vk_opcode_is_valid(uint32_t opcode) {",
        "    return opcode >= QIV_VK_OP_BASE && opcode <= QIV_VK_OP_LAST;",
        "}",
        "",
        "#endif /* QIV_GENERATED_VK_QIV_OPCODES_H */",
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
        "#ifdef VULKAN_H_",
        "struct QivVkDispatchTable {",
        "    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;",
        "    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;",
        "    PFN_vkCreateInstance vkCreateInstance = nullptr;",
    ]
    for cmd in INSTANCE_DISPATCH_CMDS:
        lines.append(f"    PFN_{cmd} {cmd} = nullptr;")
    for cmd in DEVICE_DISPATCH_CMDS:
        lines.append(f"    PFN_{cmd} {cmd} = nullptr;")

    lines.extend([
        "",
        "    [[nodiscard]] bool load_instance(VkInstance inst) noexcept {",
        "        if (vkGetInstanceProcAddr == nullptr || inst == VK_NULL_HANDLE) {",
        "            return false;",
        "        }",
        "        bool ok = true;",
    ])
    for cmd in INSTANCE_DISPATCH_CMDS:
        lines.append(
            f"        {cmd} = reinterpret_cast<PFN_{cmd}>(vkGetInstanceProcAddr(inst, \"{cmd}\")); ok &= ({cmd} != nullptr);"
        )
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
    for cmd in DEVICE_DISPATCH_CMDS:
        lines.append(
            f"        {cmd} = reinterpret_cast<PFN_{cmd}>(vkGetDeviceProcAddr(dev, \"{cmd}\")); ok &= ({cmd} != nullptr);"
        )
    lines.extend([
        "        return ok;",
        "    }",
        "};",
        "#endif // VULKAN_H_",
        "",
        "} // namespace qiv::gfx",
        "",
    ])
    out_path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate QivPlayer Vulkan wire opcodes & dispatch from vk.xml")
    parser.add_argument("--vk-xml", required=True, type=pathlib.Path)
    parser.add_argument("--out-dir", required=True, type=pathlib.Path)
    args = parser.parse_args()

    if not args.vk_xml.is_file():
        print(f"ERROR: vk.xml not found at {args.vk_xml}", file=sys.stderr)
        return 1

    commands = parse_vk_commands(args.vk_xml)
    if len(commands) < 100:
        print(f"ERROR: parsed only {len(commands)} Vulkan commands from {args.vk_xml}", file=sys.stderr)
        return 1

    args.out_dir.mkdir(parents=True, exist_ok=True)
    emit_opcodes_header(commands, args.out_dir / "vk_qiv_opcodes.h")
    emit_wire_header(args.out_dir / "vk_qiv_wire.hpp")
    print(f"[QivPlayer VkCodegen] Generated {len(commands)} Vulkan 1.3 opcodes + dispatch into {args.out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
