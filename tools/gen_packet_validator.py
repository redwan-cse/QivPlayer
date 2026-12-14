#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Auto-generates per-opcode wire bounds & scalar/NUL pre-validation from emugen .in/.attrib/.types."""

from __future__ import annotations

import pathlib
import re
import sys
from dataclasses import dataclass, field

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
PROTO_DIR = REPO_ROOT / "common" / "gfx_proto"
OUT_FILE = REPO_ROOT / "common" / "generated" / "gfx" / "qiv_packet_validator_gen.hpp"
PROTOCOLS = ("renderControl_qiv", "egl_qiv", "gles2_qiv")

SIGNED_TYPES = {"int32_t", "int64_t", "GLint", "GLint64", "GLsizei", "GLintptr", "GLsizeiptr"}
LARGE_OUT_OPS = {"rcReadColorBuffer", "glReadPixelsBuf"}


@dataclass
class Param:
    raw_type: str
    base_type: str
    is_ptr: bool
    name: str
    wire_bytes: int
    direction: str = "in"
    len_expr: str = ""
    null_allowed: bool = False
    is_large: bool = False


@dataclass
class Entry:
    proto: str
    name: str
    ret_type: str
    params: list[Param] = field(default_factory=list)


def parse_types(path: pathlib.Path) -> dict[str, int]:
    type_bits: dict[str, int] = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) >= 2:
            type_bits[parts[0]] = int(parts[1]) // 8
    return type_bits


def parse_attrib(path: pathlib.Path) -> dict[str, dict[str, dict[str, str]]]:
    attribs: dict[str, dict[str, dict[str, str]]] = {}
    cur_fn: str | None = None
    for raw in path.read_text(encoding="utf-8").splitlines():
        if not raw.strip() or raw.strip().startswith("#"):
            continue
        if not raw[0].isspace():
            cur_fn = raw.strip()
            if cur_fn != "GLOBAL":
                attribs.setdefault(cur_fn, {})
            continue
        if cur_fn is None or cur_fn == "GLOBAL":
            continue
        parts = raw.strip().split(None, 2)
        if len(parts) < 3:
            continue
        kind, pname, val = parts[0], parts[1], parts[2].strip()
        pinfo = attribs[cur_fn].setdefault(pname, {})
        if kind == "dir":
            pinfo["dir"] = val
        elif kind == "len":
            pinfo["len"] = val
        elif kind == "var_flag":
            pinfo["flags"] = (pinfo.get("flags", "") + " " + val).strip()
    return attribs


def parse_in(proto: str, path: pathlib.Path, type_bytes: dict[str, int], attribs: dict) -> list[Entry]:
    entries: list[Entry] = []
    fn_re = re.compile(r"^GL_ENTRY\(([^,]+),\s*([A-Za-z0-9_]+)(?:,\s*(.*))?\)\s*$")
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        m = fn_re.match(line)
        if not m:
            raise RuntimeError(f"{path}: cannot parse line: {line}")
        ret_type = m.group(1).strip()
        fn_name = m.group(2).strip()
        params_str = (m.group(3) or "").strip()
        params: list[Param] = []
        if params_str and params_str != "void":
            for pstr in [p.strip() for p in params_str.split(",") if p.strip()]:
                # Split type and parameter name (last identifier)
                pm = re.match(r"^(.*\S)\s+([A-Za-z_][A-Za-z0-9_]*)$", pstr)
                if not pm:
                    raise RuntimeError(f"{path}:{fn_name}: cannot parse param '{pstr}'")
                raw_type = pm.group(1).strip()
                pname = pm.group(2).strip()
                is_ptr = "*" in raw_type
                clean_type = re.sub(r"\bconst\b", "", raw_type).strip()
                clean_type = re.sub(r"\s*\*\s*", "*", clean_type)
                wbytes = 4 if is_ptr else type_bytes.get(clean_type, 4)
                pinfo = attribs.get(fn_name, {}).get(pname, {})
                flags = pinfo.get("flags", "").split()
                params.append(
                    Param(
                        raw_type=raw_type,
                        base_type=clean_type,
                        is_ptr=is_ptr,
                        name=pname,
                        wire_bytes=wbytes,
                        direction=pinfo.get("dir", "in"),
                        len_expr=pinfo.get("len", ""),
                        null_allowed=("nullAllowed" in flags),
                        is_large=("isLarge" in flags),
                    )
                )
        entries.append(Entry(proto=proto, name=fn_name, ret_type=ret_type, params=params))
    return entries


def read_helper_for(base_type: str, wbytes: int) -> tuple[str, str, bool]:
    signed = base_type in SIGNED_TYPES
    if wbytes == 1:
        return ("uint8_t", "read_u8", False)
    if wbytes == 8:
        return ("int64_t", "read_i64", True) if signed else ("uint64_t", "read_u64", False)
    return ("int32_t", "read_i32", True) if signed else ("uint32_t", "read_u32", False)


def is_strlen_expr(len_expr: str) -> bool:
    expr = len_expr.strip()
    if expr.startswith("(") and expr.endswith(")"):
        expr = expr[1:-1].strip()
    return bool(re.match(r"^strlen\([A-Za-z0-9_]+\)\s*\+\s*1$", expr))


def emit_case(entry: Entry) -> list[str]:
    lines: list[str] = [f"        case OP_{entry.name}: {{"]
    lines.append("            uint64_t off = 8ULL;")
    # Track read scalar variables and pointer metadata for post-layout validation.
    scalar_vars: dict[str, tuple[str, bool]] = {}  # name -> (cpp_var, is_signed)
    ptr_checks: list[tuple[Param, str, str]] = []  # (param, size_var, data_off_var)
    out_size_vars: list[tuple[str, bool]] = []  # (size_var, is_large)

    for idx, p in enumerate(entry.params):
        if p.is_ptr:
            size_var = f"sz_{idx}_{p.name}"
            lines.append("            if (off + 4ULL > pkt_len) { return {PacketStatus::Invalid, opcode, pkt_len}; }")
            lines.append("            if (buf.size() < off + 4ULL) { return {PacketStatus::Incomplete, opcode, pkt_len}; }")
            lines.append(f"            const uint32_t {size_var} = read_u32(static_cast<size_t>(off));")
            lines.append("            off += 4ULL;")
            data_off_var = ""
            if p.direction == "in":
                if is_strlen_expr(p.len_expr):
                    data_off_var = f"doff_{idx}_{p.name}"
                    lines.append(f"            const uint64_t {data_off_var} = off;")
                lines.append(f"            if (off + {size_var} > pkt_len) {{ return {{PacketStatus::Invalid, opcode, pkt_len}}; }}")
                lines.append(f"            off += {size_var};")
            else:
                if p.is_large:
                    raise RuntimeError(
                        f"{entry.name}.{p.name}: emugen forbids var_flag isLarge on dir out parameters"
                    )
                out_size_vars.append((size_var, entry.name in LARGE_OUT_OPS))
            ptr_checks.append((p, size_var, data_off_var))
        else:
            cpp_type, helper, is_signed = read_helper_for(p.base_type, p.wire_bytes)
            var_name = f"v_{idx}_{p.name}"
            lines.append(
                f"            if (off + {p.wire_bytes}ULL > pkt_len) {{ return {{PacketStatus::Invalid, opcode, pkt_len}}; }}"
            )
            lines.append(
                f"            if (buf.size() < off + {p.wire_bytes}ULL) {{ return {{PacketStatus::Incomplete, opcode, pkt_len}}; }}"
            )
            lines.append(f"            const {cpp_type} {var_name} = {helper}(static_cast<size_t>(off));")
            lines.append(f"            (void){var_name};")
            lines.append(f"            off += {p.wire_bytes}ULL;")
            scalar_vars[p.name] = (var_name, is_signed)

    # Reject trailing garbage bytes inside pkt_len (checksums are disabled: checksumByteSize() == 0).
    lines.append("            if (off != pkt_len) { return {PacketStatus::Invalid, opcode, pkt_len}; }")

    # Full packet must be buffered before inspecting payload bytes (e.g. memchr).
    lines.append("            if (buf.size() < pkt_len) { return {PacketStatus::Incomplete, opcode, pkt_len}; }")

    # Enforce reply buffer cap.
    if out_size_vars:
        has_large = any(large for _, large in out_size_vars)
        cap_const = "kMaxLargeReplyBytes" if has_large else "kMaxReplyBytes"
        sum_expr = " + ".join(f"static_cast<uint64_t>({sv})" for sv, _ in out_size_vars)
        lines.append(f"            if ({sum_expr} > {cap_const}) {{ return {{PacketStatus::Invalid, opcode, pkt_len}}; }}")

    # Enforce per-pointer len expressions (exact count/size/NUL checks).
    for p, size_var, data_off_var in ptr_checks:
        expr = p.len_expr.strip()
        if expr.startswith("(") and expr.endswith(")"):
            inner = expr[1:-1].strip()
        else:
            inner = expr

        # 1. C-string: strlen(name) + 1
        if re.match(r"^strlen\([A-Za-z0-9_]+\)\s*\+\s*1$", inner):
            if p.null_allowed:
                lines.append(
                    f"            if ({size_var} != 0u && std::memchr(buf.data() + static_cast<size_t>({data_off_var}), '\\0', {size_var}) == nullptr) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            else:
                lines.append(
                    f"            if ({size_var} == 0u || std::memchr(buf.data() + static_cast<size_t>({data_off_var}), '\\0', {size_var}) == nullptr) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            continue

        # 2. Fixed single scalar: sizeof(T)
        m_sizeof = re.match(r"^sizeof\(([A-Za-z0-9_ ]+)\)$", inner)
        if m_sizeof:
            tname = m_sizeof.group(1).strip()
            if p.null_allowed:
                lines.append(
                    f"            if ({size_var} != 0u && {size_var} != sizeof({tname})) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            else:
                lines.append(
                    f"            if ({size_var} != sizeof({tname})) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            continue

        # 3. Array with multiplier: sizeof(T) * K * count  OR  sizeof(T) * count
        m_mul3 = re.match(r"^sizeof\(([A-Za-z0-9_ ]+)\)\s*\*\s*(\d+)\s*\*\s*([A-Za-z0-9_]+)$", inner)
        m_mul2 = re.match(r"^sizeof\(([A-Za-z0-9_ ]+)\)\s*\*\s*([A-Za-z0-9_]+)$", inner)
        if m_mul3 or m_mul2:
            if m_mul3:
                tname, mult_str, cnt_name = m_mul3.group(1).strip(), m_mul3.group(2), m_mul3.group(3)
                mult_val = int(mult_str)
            else:
                tname, cnt_name = m_mul2.group(1).strip(), m_mul2.group(2)
                mult_val = 1
            cnt_var, is_signed = scalar_vars[cnt_name]
            if is_signed:
                lines.append(f"            if ({cnt_var} < 0) {{ return {{PacketStatus::Invalid, opcode, pkt_len}}; }}")
            expected = f"static_cast<uint64_t>({cnt_var}) * {mult_val}ULL * sizeof({tname})"
            if p.null_allowed:
                lines.append(
                    f"            if ({size_var} != 0u && {expected} != {size_var}) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            else:
                lines.append(
                    f"            if ({expected} != {size_var}) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            continue

        # 4. Direct scalar byte count variable (e.g. len, bytes, dataBytes, bufSize, size, imageSize, attribs_size)
        if inner in scalar_vars:
            cnt_var, is_signed = scalar_vars[inner]
            if is_signed:
                lines.append(f"            if ({cnt_var} < 0) {{ return {{PacketStatus::Invalid, opcode, pkt_len}}; }}")
            if entry.name == "glShaderString":
                lines.append(
                    f"            if (static_cast<uint64_t>({cnt_var}) > {size_var}) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            elif entry.name == "glBufferData":
                lines.append(
                    f"            if (static_cast<uint64_t>({cnt_var}) > kMaxBufferAllocBytes) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
                lines.append(
                    f"            if ({size_var} != 0u && static_cast<uint64_t>({cnt_var}) != {size_var}) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            elif entry.name in ("rcCreateColorBufferQiv", "rcOpenColorBufferQiv") and p.name == "token":
                lines.append(
                    f"            if ({cnt_var} != 16u || {size_var} != 16u) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            elif entry.name == "glBufferSubData":
                off_var, _ = scalar_vars["offset"]
                lines.append(f"            if ({off_var} < 0) {{ return {{PacketStatus::Invalid, opcode, pkt_len}}; }}")
                lines.append(
                    f"            if (static_cast<uint64_t>({cnt_var}) != {size_var}) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            elif p.null_allowed:
                lines.append(
                    f"            if ({size_var} != 0u && static_cast<uint64_t>({cnt_var}) != {size_var}) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            else:
                lines.append(
                    f"            if (static_cast<uint64_t>({cnt_var}) != {size_var}) "
                    "{ return {PacketStatus::Invalid, opcode, pkt_len}; }"
                )
            continue

        raise RuntimeError(f"{entry.name}: unsupported len expression '{expr}' for param '{p.name}'")

    lines.append("            return {PacketStatus::Valid, opcode, pkt_len};")
    lines.append("        }")
    return lines


def main() -> int:
    all_entries: list[Entry] = []
    for proto in PROTOCOLS:
        type_bytes = parse_types(PROTO_DIR / f"{proto}.types")
        attribs = parse_attrib(PROTO_DIR / f"{proto}.attrib")
        all_entries.extend(parse_in(proto, PROTO_DIR / f"{proto}.in", type_bytes, attribs))

    out: list[str] = [
        "// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0",
        "// Generated Code - DO NOT EDIT !! (generated by tools/gen_packet_validator.py)",
        "#pragma once",
        "",
        "#include \"egl_qiv_opcodes.h\"",
        "#undef OP_last",
        "#include \"gles2_qiv_opcodes.h\"",
        "#undef OP_last",
        "#include \"renderControl_qiv_opcodes.h\"",
        "#undef OP_last",
        "#include \"renderControl_qiv_types.h\"",
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "#include <cstring>",
        "#include <span>",
        "",
        "namespace qiv::gfx {",
        "",
        "enum class PacketStatus {",
        "    Incomplete,",
        "    Valid,",
        "    Invalid,",
        "};",
        "",
        "struct PacketValidation {",
        "    PacketStatus status = PacketStatus::Invalid;",
        "    uint32_t opcode = 0;",
        "    uint32_t packet_len = 0;",
        "};",
        "",
        "[[nodiscard]] inline PacketValidation validate_generated_emugen_packet(std::span<const uint8_t> buf) noexcept {",
        "    constexpr uint32_t kMaxPacketBytes = 64u * 1024u * 1024u;",
        "    constexpr uint32_t kMaxReplyBytes = 512u * 1024u;",
        "    constexpr uint32_t kMaxLargeReplyBytes = 64u * 1024u * 1024u;",
        "    constexpr uint64_t kMaxBufferAllocBytes = 256ULL * 1024ULL * 1024ULL;",
        "",
        "    if (buf.size() < 8u) {",
        "        return {PacketStatus::Incomplete, 0u, 0u};",
        "    }",
        "",
        "    auto read_u8 = [&](size_t pos) noexcept -> uint8_t { return buf[pos]; };",
        "    auto read_u32 = [&](size_t pos) noexcept -> uint32_t {",
        "        uint32_t v = 0; std::memcpy(&v, buf.data() + pos, sizeof(v)); return v;",
        "    };",
        "    auto read_i32 = [&](size_t pos) noexcept -> int32_t {",
        "        int32_t v = 0; std::memcpy(&v, buf.data() + pos, sizeof(v)); return v;",
        "    };",
        "    auto read_u64 = [&](size_t pos) noexcept -> uint64_t {",
        "        uint64_t v = 0; std::memcpy(&v, buf.data() + pos, sizeof(v)); return v;",
        "    };",
        "    auto read_i64 = [&](size_t pos) noexcept -> int64_t {",
        "        int64_t v = 0; std::memcpy(&v, buf.data() + pos, sizeof(v)); return v;",
        "    };",
        "    (void)read_u8; (void)read_i32; (void)read_u64; (void)read_i64;",
        "",
        "    const uint32_t opcode = read_u32(0u);",
        "    const uint32_t pkt_len = read_u32(4u);",
        "    if (pkt_len < 8u || pkt_len > kMaxPacketBytes) {",
        "        return {PacketStatus::Invalid, opcode, pkt_len};",
        "    }",
        "",
        "    switch (opcode) {",
    ]

    for entry in all_entries:
        out.extend(emit_case(entry))

    out.extend(
        [
            "        default:",
            "            return {PacketStatus::Invalid, opcode, pkt_len};",
            "    }",
            "}",
            "",
            "} // namespace qiv::gfx",
            "",
        ]
    )

    OUT_FILE.parent.mkdir(parents=True, exist_ok=True)
    OUT_FILE.write_text("\n".join(out), encoding="utf-8", newline="\n")
    print(f"[QivPlayer Codegen] Generated {OUT_FILE.relative_to(REPO_ROOT)} ({len(all_entries)} opcodes).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
