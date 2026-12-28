#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Deterministic Digitalis ARM64 NDK proxy library & flagship symbol auditor (Phase 7B.1).

Audits an out-of-tree Digitalis (`frameworks/libs/binary_translation`, together with its
companion AOSP `frameworks/libs/native_bridge_support` tree when present) against
QivPlayer's mandatory Tier-1 NDK proxy library set and flagship ARM64 app/engine symbol
baselines (Facebook, Chrome/Trichrome, Unity, Unreal Engine 4/5, Godot).

Supports:
  - `--digitalis-dir <path> [--native-bridge-support-dir <path>] [--json-out <path>]`:
    audit a real Digitalis checkout.
  - `--self-test`: execute deterministic positive and negative fixtures in temp dirs
    without requiring an AOSP mount (wired into `tools/ci_linux_check.sh` Step 1/8).
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys
import tempfile
from typing import Any

MANDATORY_TIER1_LIBS: tuple[str, ...] = (
    "liblog",
    "libz",
    "libEGL",
    "libGLESv1_CM",
    "libGLESv2",
    "libGLESv3",
    "libandroid",
    "libjnigraphics",
    "libmediandk",
    "libaaudio",
    "libOpenSLES",
    "libvulkan",
    "libcamera2ndk",
    "libnativewindow",
    "libbinder_ndk",
    "libsync",
    "libm",
    "libc",
    "libdl",
)

# Each requirement is either an exact symbol name or a prefix (ending with "*"),
# paired with the candidate Android NDK libraries where Berberis/Digitalis may host it.
CRITICAL_SYMBOL_REQUIREMENTS: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("AAudioStreamBuilder_*", ("libaaudio",)),
    ("AMediaCodec_*", ("libmediandk",)),
    ("AMediaExtractor_*", ("libmediandk",)),
    ("AChoreographer_*", ("libandroid",)),
    ("AHardwareBuffer_*", ("libnativewindow", "libandroid")),
    ("ANativeWindow_*", ("libnativewindow", "libandroid")),
    ("vkGetInstanceProcAddr", ("libvulkan",)),
    ("vkGetDeviceProcAddr", ("libvulkan",)),
    ("eglGetProcAddress", ("libEGL",)),
)

UNSUPPORTED_CALL_METHODS = frozenset({
    "do_not_call",
    "unsupported",
    "not_implemented",
    "stub_abort",
})


def strip_make_comments(text: str) -> str:
    """Remove `#` comments from Makefile text while keeping code tokens intact."""
    lines = []
    for line in text.splitlines():
        idx = line.find("#")
        if idx != -1:
            line = line[:idx]
        lines.append(line)
    return "\n".join(lines)


def strip_cpp_comments(text: str) -> str:
    """Remove C/C++ line and block comments so commented-out symbols are ignored."""
    no_block = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//.*", "", no_block)


def resolve_native_bridge_support_dir(
    digitalis_dir: pathlib.Path,
    explicit_nbs_dir: pathlib.Path | None = None,
) -> pathlib.Path | None:
    if explicit_nbs_dir is not None:
        return explicit_nbs_dir if explicit_nbs_dir.is_dir() else None
    sibling = digitalis_dir.parent / "native_bridge_support"
    return sibling if sibling.is_dir() else None


def discover_mk_declared_libs(
    digitalis_dir: pathlib.Path,
    nbs_dir: pathlib.Path | None = None,
) -> set[str]:
    """Parse enable_arm64_to_x86_64.mk, berberis_config.mk, and native_bridge_support.mk."""
    declared: set[str] = set()
    mk_files: list[pathlib.Path] = []
    primary_mk = digitalis_dir / "enable_arm64_to_x86_64.mk"
    if primary_mk.is_file():
        mk_files.append(primary_mk)
    for extra in sorted(digitalis_dir.glob("*.mk")):
        if extra not in mk_files:
            mk_files.append(extra)
    api_dir = digitalis_dir / "android_api"
    if api_dir.is_dir():
        for extra in sorted(api_dir.rglob("*.mk")):
            mk_files.append(extra)
    if nbs_dir is not None:
        nbs_mk = nbs_dir / "native_bridge_support.mk"
        if nbs_mk.is_file():
            mk_files.append(nbs_mk)

    token_re = re.compile(r"[A-Za-z0-9_.\-]+")
    proxy_re = re.compile(
        r"^(?:libberberis_proxy_|libnative_bridge_guest_)?(lib[A-Za-z0-9_]+?)(?:\.bootstrap)?(?:\.native_bridge|\.so)?$"
    )
    for mk in mk_files:
        clean = strip_make_comments(mk.read_text(encoding="utf-8", errors="replace"))
        for tok in token_re.findall(clean):
            m = proxy_re.match(tok)
            if m:
                declared.add(m.group(1))
    return declared


def _extract_json_symbols(data: Any, supported: set[str], unsupported: set[str]) -> None:
    """Extract supported vs explicitly-unsupported symbols from Berberis JSON API specs."""
    if not isinstance(data, dict):
        return
    for key in ("symbols", "functions"):
        table = data.get(key)
        if not isinstance(table, dict):
            continue
        for sym_name, meta in table.items():
            if not isinstance(sym_name, str) or not sym_name:
                continue
            is_bad = False
            if isinstance(meta, dict):
                cm = str(meta.get("call_method", "")).strip().lower()
                if cm in UNSUPPORTED_CALL_METHODS:
                    is_bad = True
                if meta.get("is_unsupported") is True or meta.get("unsupported") is True:
                    is_bad = True
                if meta.get("do_not_call") is True:
                    is_bad = True
            if is_bad:
                unsupported.add(sym_name)
                supported.discard(sym_name)
            else:
                if sym_name not in unsupported:
                    supported.add(sym_name)


def _extract_trampoline_table_symbols(
    text: str,
    supported: set[str],
    unsupported: set[str],
    *,
    is_override: bool = False,
) -> None:
    """Parse Berberis `trampolines_arm64_to_x86_64-inl.h` and `digitalis_extra_proxy` tables."""
    clean = strip_cpp_comments(text)
    # Match entries of the form: {"SymbolName", HandlerExpr, ...}
    entry_re = re.compile(r'\{\s*"([A-Za-z_][A-Za-z0-9_]*)"\s*,\s*([^,}]+)')
    for m in entry_re.finditer(clean):
        sym = m.group(1)
        handler = m.group(2).strip()
        if "DoBadTrampoline" in handler:
            if not is_override:
                unsupported.add(sym)
                supported.discard(sym)
        else:
            if is_override:
                unsupported.discard(sym)
                supported.add(sym)
            elif sym not in unsupported:
                supported.add(sym)


def _extract_cc_symbols(text: str, supported: set[str]) -> None:
    """Extract custom trampoline symbol definitions from Berberis proxy C/C++ sources."""
    clean = strip_cpp_comments(text)
    for pat in (
        r"\bDoCustomTrampoline(?:WithThunk)?_([A-Za-z_][A-Za-z0-9_]*)\b",
        r"\bDEFINE_INTERCEPTABLE_STUB_FUNCTION\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)",
        r"\bINIT_INTERCEPTABLE_STUB_FUNCTION\s*\([^,]+,\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)",
        r"\bDEFINE_TRAMPOLINE\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)",
    ):
        for m in re.finditer(pat, clean):
            supported.add(m.group(1))


def collect_lib_symbols(
    digitalis_dir: pathlib.Path,
    lib_name: str,
    nbs_dir: pathlib.Path | None = None,
) -> tuple[set[str], set[str]]:
    """Collect supported and explicitly-unsupported symbols declared for `lib_name`."""
    supported: set[str] = set()
    unsupported: set[str] = set()

    candidate_dirs: list[pathlib.Path] = []
    for base_root in (digitalis_dir, nbs_dir):
        if base_root is None:
            continue
        api_root = base_root / "android_api"
        if not api_root.is_dir():
            continue
        direct = api_root / lib_name
        if direct.is_dir():
            candidate_dirs.append(direct)
        else:
            for d in sorted(api_root.iterdir()):
                if d.is_dir() and d.name.lower() == lib_name.lower():
                    candidate_dirs.append(d)

    # Pass 1: JSON API specs (authoritative support / do_not_call metadata).
    for cdir in candidate_dirs:
        for jp in sorted(cdir.rglob("*.json")):
            try:
                parsed = json.loads(jp.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError):
                continue
            _extract_json_symbols(parsed, supported, unsupported)

    # Pass 2: Generated ARM64->x86_64 trampoline tables (`trampolines_arm64_to_x86_64-inl.h`).
    for cdir in candidate_dirs:
        for hp in sorted(cdir.rglob("*arm64_to_x86_64*.h")):
            _extract_trampoline_table_symbols(
                hp.read_text(encoding="utf-8", errors="replace"),
                supported,
                unsupported,
                is_override=False,
            )

    # Pass 3: Library-local custom trampoline C/C++ files (do not override JSON/table unsupported).
    for cdir in candidate_dirs:
        for cp in sorted(cdir.rglob("*")):
            if cp.is_file() and cp.suffix in {".cc", ".cpp", ".c", ".h", ".hpp"}:
                if "test" in cp.name.lower() or "arm64_to_x86_64" in cp.name.lower():
                    continue
                found_cc: set[str] = set()
                _extract_cc_symbols(cp.read_text(encoding="utf-8", errors="replace"), found_cc)
                supported.update(found_cc - unsupported)

    # Pass 4: Digitalis extra proxy overrides (`android_api/digitalis_extra_proxy/*<lib>*.cc`),
    # which explicitly replace upstream `DoBadTrampoline` stubs with real arm64->x86_64 thunks.
    extra_dir = digitalis_dir / "android_api" / "digitalis_extra_proxy"
    if extra_dir.is_dir():
        lib_lower = lib_name.lower()
        for cp in sorted(extra_dir.glob("*.cc")):
            name_lower = cp.name.lower()
            if "test" in name_lower:
                continue
            if re.search(rf"(?<![a-z0-9]){re.escape(lib_lower)}(?![a-z0-9])", name_lower):
                text = cp.read_text(encoding="utf-8", errors="replace")
                _extract_trampoline_table_symbols(text, supported, unsupported, is_override=True)
                override_cc: set[str] = set()
                _extract_cc_symbols(text, override_cc)
                for sym in override_cc:
                    unsupported.discard(sym)
                    supported.add(sym)

    return supported, unsupported


def audit_digitalis_tree(
    digitalis_dir: pathlib.Path,
    nbs_dir: pathlib.Path | None = None,
) -> dict[str, Any]:
    """Run the full Digitalis proxy library & flagship symbol audit."""
    resolved_nbs = resolve_native_bridge_support_dir(digitalis_dir, nbs_dir)
    if not digitalis_dir.is_dir():
        return {
            "ok": False,
            "error": f"Digitalis directory not found: {digitalis_dir}",
            "digitalis_dir": str(digitalis_dir),
            "native_bridge_support_dir": str(resolved_nbs) if resolved_nbs else None,
            "declared_lib_count": 0,
            "missing_libraries": list(MANDATORY_TIER1_LIBS),
            "missing_symbols": [req for req, _ in CRITICAL_SYMBOL_REQUIREMENTS],
            "unsupported_symbols": [],
            "symbol_matches": {},
        }

    primary_mk = digitalis_dir / "enable_arm64_to_x86_64.mk"
    if not primary_mk.is_file():
        return {
            "ok": False,
            "error": f"enable_arm64_to_x86_64.mk not found under {digitalis_dir}",
            "digitalis_dir": str(digitalis_dir),
            "native_bridge_support_dir": str(resolved_nbs) if resolved_nbs else None,
            "declared_lib_count": 0,
            "missing_libraries": list(MANDATORY_TIER1_LIBS),
            "missing_symbols": [req for req, _ in CRITICAL_SYMBOL_REQUIREMENTS],
            "unsupported_symbols": [],
            "symbol_matches": {},
        }

    declared_libs = discover_mk_declared_libs(digitalis_dir, resolved_nbs)
    missing_libs = [lib for lib in MANDATORY_TIER1_LIBS if lib not in declared_libs]

    lib_symbol_cache: dict[str, tuple[set[str], set[str]]] = {}
    lib_counts: dict[str, dict[str, int]] = {}
    for lib in MANDATORY_TIER1_LIBS:
        sup, unsup = collect_lib_symbols(digitalis_dir, lib, resolved_nbs)
        lib_symbol_cache[lib] = (sup, unsup)
        lib_counts[lib] = {"supported": len(sup), "unsupported": len(unsup)}

    missing_symbols: list[str] = []
    unsupported_hits: list[str] = []
    symbol_matches: dict[str, list[str]] = {}

    for pattern, candidate_libs in CRITICAL_SYMBOL_REQUIREMENTS:
        matched: list[str] = []
        unsup_for_req: list[str] = []
        is_prefix = pattern.endswith("*")
        prefix = pattern[:-1] if is_prefix else pattern

        for lib in candidate_libs:
            sup, unsup = lib_symbol_cache.get(lib, (set(), set()))
            if is_prefix:
                for s in sorted(sup):
                    if s.startswith(prefix):
                        matched.append(f"{lib}:{s}")
                for u in sorted(unsup):
                    if u.startswith(prefix):
                        unsup_for_req.append(f"{lib}:{u}")
            else:
                if pattern in sup:
                    matched.append(f"{lib}:{pattern}")
                if pattern in unsup:
                    unsup_for_req.append(f"{lib}:{pattern}")

        symbol_matches[pattern] = matched
        if not matched:
            missing_symbols.append(pattern)
        if unsup_for_req:
            unsupported_hits.extend(unsup_for_req)

    ok = (len(missing_libs) == 0) and (len(missing_symbols) == 0)
    return {
        "ok": ok,
        "error": None if ok else "Missing mandatory Digitalis NDK proxy libraries or flagship symbols",
        "digitalis_dir": str(digitalis_dir),
        "native_bridge_support_dir": str(resolved_nbs) if resolved_nbs else None,
        "declared_lib_count": len(declared_libs),
        "declared_libraries": sorted(declared_libs),
        "mandatory_tier1_count": len(MANDATORY_TIER1_LIBS),
        "tier1_symbol_counts": lib_counts,
        "missing_libraries": missing_libs,
        "missing_symbols": missing_symbols,
        "unsupported_symbols": sorted(set(unsupported_hits)),
        "symbol_matches": symbol_matches,
    }


def _build_fixture_tree(
    root: pathlib.Path,
    *,
    omit_libs: set[str] | None = None,
    comment_out_libs: set[str] | None = None,
    omit_symbols: set[str] | None = None,
    unsupported_symbols: set[str] | None = None,
) -> pathlib.Path:
    omit_libs = omit_libs or set()
    comment_out_libs = comment_out_libs or set()
    omit_symbols = omit_symbols or set()
    unsupported_symbols = unsupported_symbols or set()

    root.mkdir(parents=True, exist_ok=True)
    mk_lines = ["PRODUCT_PACKAGES += \\"]
    for lib in MANDATORY_TIER1_LIBS:
        if lib in omit_libs:
            continue
        if lib in comment_out_libs:
            mk_lines.append(f"    # libberberis_proxy_{lib} \\")
        else:
            mk_lines.append(f"    libberberis_proxy_{lib} \\")
    (root / "enable_arm64_to_x86_64.mk").write_text("\n".join(mk_lines) + "\n", encoding="utf-8")

    sample_symbols: dict[str, dict[str, dict[str, Any]]] = {
        "libaaudio": {
            "AAudioStreamBuilder_openStream": {"call_method": "default"},
            "AAudioStreamBuilder_setSampleRate": {"call_method": "default"},
        },
        "libmediandk": {
            "AMediaCodec_createDecoderByType": {"call_method": "default"},
            "AMediaExtractor_new": {"call_method": "default"},
        },
        "libandroid": {
            "AChoreographer_getInstance": {"call_method": "default"},
            "ANativeWindow_fromSurface": {"call_method": "default"},
        },
        "libnativewindow": {
            "AHardwareBuffer_allocate": {"call_method": "default"},
            "ANativeWindow_acquire": {"call_method": "default"},
        },
        "libvulkan": {
            "vkGetInstanceProcAddr": {"call_method": "custom_trampoline"},
            "vkGetDeviceProcAddr": {"call_method": "custom_trampoline"},
        },
        "libEGL": {
            "eglGetProcAddress": {"call_method": "custom_trampoline"},
        },
    }

    for lib, syms in sample_symbols.items():
        proxy_dir = root / "android_api" / lib / "proxy"
        proxy_dir.mkdir(parents=True, exist_ok=True)
        filtered: dict[str, dict[str, Any]] = {}
        for name, meta in syms.items():
            if name in omit_symbols:
                continue
            entry = dict(meta)
            if name in unsupported_symbols:
                entry["call_method"] = "do_not_call"
            filtered[name] = entry
        (proxy_dir / "arm64_to_x86_64.json").write_text(
            json.dumps({"symbols": filtered}, indent=2) + "\n",
            encoding="utf-8",
        )
    return root


def _build_nbs_trampoline_fixture(parent: pathlib.Path, *, with_override: bool) -> pathlib.Path:
    """Build an AOSP 16-shaped binary_translation + sibling native_bridge_support fixture."""
    bt = parent / "binary_translation"
    nbs = parent / "native_bridge_support"
    bt.mkdir(parents=True, exist_ok=True)
    nbs.mkdir(parents=True, exist_ok=True)

    (bt / "enable_arm64_to_x86_64.mk").write_text(
        "include frameworks/libs/binary_translation/berberis_config.mk\n",
        encoding="utf-8",
    )
    (bt / "berberis_config.mk").write_text(
        "BERBERIS_PRODUCT_PACKAGES_ARM64_TO_X86_64 := \\\n"
        + " \\\n".join(f"    libberberis_proxy_{lib}" for lib in MANDATORY_TIER1_LIBS if lib not in {"liblog", "libz", "libsync", "libdl"})
        + "\n",
        encoding="utf-8",
    )
    (nbs / "native_bridge_support.mk").write_text(
        "NATIVE_BRIDGE_ORIG_GUEST_LIBS := liblog libz libsync libdl.bootstrap\n",
        encoding="utf-8",
    )

    trampolines: dict[str, list[tuple[str, str]]] = {
        "libaaudio": [("AAudioStreamBuilder_openStream", "GetTrampolineFunc<auto(void*, void*) -> int32_t>()")],
        "libmediandk": [
            ("AMediaCodec_createDecoderByType", "GetTrampolineFunc<auto(void*) -> void*>()"),
            ("AMediaExtractor_new", "GetTrampolineFunc<auto() -> void*>()"),
        ],
        "libandroid": [("AChoreographer_getInstance", "GetTrampolineFunc<auto() -> void*>()")],
        "libnativewindow": [
            ("AHardwareBuffer_allocate", "GetTrampolineFunc<auto(void*, void*) -> int32_t>()"),
            ("ANativeWindow_acquire", "GetTrampolineFunc<auto(void*) -> void>()"),
        ],
        "libvulkan": [
            ("vkGetInstanceProcAddr", "DoCustomTrampolineWithThunk_vkGetInstanceProcAddr"),
            ("vkGetDeviceProcAddr", "DoBadTrampoline"),
        ],
        "libEGL": [("eglGetProcAddress", "DoCustomTrampolineWithThunk_eglGetProcAddress")],
    }
    for lib, entries in trampolines.items():
        pdir = nbs / "android_api" / lib / "proxy"
        pdir.mkdir(parents=True, exist_ok=True)
        lines = [f'{{"{sym}", {handler}, reinterpret_cast<void*>(NULL)}},' for sym, handler in entries]
        (pdir / "trampolines_arm64_to_x86_64-inl.h").write_text("\n".join(lines) + "\n", encoding="utf-8")

    if with_override:
        extra = bt / "android_api" / "digitalis_extra_proxy"
        extra.mkdir(parents=True, exist_ok=True)
        (extra / "digitalis_extra_libvulkan_trampolines.cc").write_text(
            '{"vkGetDeviceProcAddr", DoCustomTrampoline_vkGetDeviceProcAddr, nullptr},\n',
            encoding="utf-8",
        )
    return bt


def run_self_test() -> int:
    """Run deterministic positive and negative audit fixtures in temporary directories."""
    with tempfile.TemporaryDirectory(prefix="qiv_digitalis_audit_selftest_") as td:
        base = pathlib.Path(td)

        # 1. Positive JSON fixture: all 19 Tier-1 libs + all flagship symbols present -> PASS.
        pos_dir = _build_fixture_tree(base / "pos")
        pos_res = audit_digitalis_tree(pos_dir)
        if not pos_res["ok"] or pos_res["missing_libraries"] or pos_res["missing_symbols"]:
            print(f"[Digitalis Proxy Audit Self-Test] FAIL positive fixture: {pos_res}", file=sys.stderr)
            return 1

        # 2. Negative fixture: missing mandatory library (`libmediandk`) -> FAIL.
        neg_lib_dir = _build_fixture_tree(base / "neg_lib", omit_libs={"libmediandk"})
        neg_lib_res = audit_digitalis_tree(neg_lib_dir)
        if neg_lib_res["ok"] or "libmediandk" not in neg_lib_res["missing_libraries"]:
            print(f"[Digitalis Proxy Audit Self-Test] FAIL missing-lib fixture: {neg_lib_res}", file=sys.stderr)
            return 1

        # 3. Negative fixture: library only present in `#` comment -> FAIL.
        neg_cmt_dir = _build_fixture_tree(base / "neg_comment", comment_out_libs={"libvulkan"})
        neg_cmt_res = audit_digitalis_tree(neg_cmt_dir)
        if neg_cmt_res["ok"] or "libvulkan" not in neg_cmt_res["missing_libraries"]:
            print(f"[Digitalis Proxy Audit Self-Test] FAIL commented-lib fixture: {neg_cmt_res}", file=sys.stderr)
            return 1

        # 4. Negative fixture: missing flagship symbol (`vkGetDeviceProcAddr`) -> FAIL.
        neg_sym_dir = _build_fixture_tree(base / "neg_sym", omit_symbols={"vkGetDeviceProcAddr"})
        neg_sym_res = audit_digitalis_tree(neg_sym_dir)
        if neg_sym_res["ok"] or "vkGetDeviceProcAddr" not in neg_sym_res["missing_symbols"]:
            print(f"[Digitalis Proxy Audit Self-Test] FAIL missing-sym fixture: {neg_sym_res}", file=sys.stderr)
            return 1

        # 5. Negative fixture: symbol explicitly marked `do_not_call` in JSON -> FAIL.
        neg_dnc_dir = _build_fixture_tree(base / "neg_dnc", unsupported_symbols={"eglGetProcAddress"})
        neg_dnc_res = audit_digitalis_tree(neg_dnc_dir)
        if neg_dnc_res["ok"] or "eglGetProcAddress" not in neg_dnc_res["missing_symbols"]:
            print(f"[Digitalis Proxy Audit Self-Test] FAIL do_not_call fixture: {neg_dnc_res}", file=sys.stderr)
            return 1

        # 6. Negative fixture: nonexistent directory -> FAIL.
        neg_missing_dir = audit_digitalis_tree(base / "does_not_exist")
        if neg_missing_dir["ok"]:
            print("[Digitalis Proxy Audit Self-Test] FAIL nonexistent dir accepted", file=sys.stderr)
            return 1

        # 7. AOSP 16 sibling `native_bridge_support` fixture: DoBadTrampoline fails without override,
        #    and passes once `digitalis_extra_proxy` provides a real override.
        nbs_fail_bt = _build_nbs_trampoline_fixture(base / "nbs_fail", with_override=False)
        nbs_fail_res = audit_digitalis_tree(nbs_fail_bt)
        if nbs_fail_res["ok"] or "vkGetDeviceProcAddr" not in nbs_fail_res["missing_symbols"]:
            print(f"[Digitalis Proxy Audit Self-Test] FAIL nbs DoBadTrampoline fixture: {nbs_fail_res}", file=sys.stderr)
            return 1

        nbs_ok_bt = _build_nbs_trampoline_fixture(base / "nbs_ok", with_override=True)
        nbs_ok_res = audit_digitalis_tree(nbs_ok_bt)
        if not nbs_ok_res["ok"]:
            print(f"[Digitalis Proxy Audit Self-Test] FAIL nbs override fixture: {nbs_ok_res}", file=sys.stderr)
            return 1

        # 9. Regression fixture: `digitalis_extra_proxy` filename substring collision
        #    (`libm` must NOT match `digitalis_extra_libmediandk_trampolines.cc`, and
        #     `libc` must NOT match `digitalis_extra_libcamera2ndk_trampolines.cc`).
        col_bt = _build_nbs_trampoline_fixture(base / "nbs_collision", with_override=True)
        col_nbs = col_bt.parent / "native_bridge_support"
        (col_nbs / "android_api" / "libm" / "proxy").mkdir(parents=True, exist_ok=True)
        (col_nbs / "android_api" / "libm" / "proxy" / "trampolines_arm64_to_x86_64-inl.h").write_text(
            'const KnownTrampoline kKnownTrampolines[] = {\n'
            '  {"qiv_bad_libm_sym", DoBadTrampoline, nullptr},\n'
            '};\n',
            encoding="utf-8",
        )
        (col_nbs / "android_api" / "libc" / "proxy").mkdir(parents=True, exist_ok=True)
        (col_nbs / "android_api" / "libc" / "proxy" / "trampolines_arm64_to_x86_64-inl.h").write_text(
            'const KnownTrampoline kKnownTrampolines[] = {\n'
            '  {"qiv_bad_libc_sym", DoBadTrampoline, nullptr},\n'
            '};\n',
            encoding="utf-8",
        )
        extra_dir = col_bt / "android_api" / "digitalis_extra_proxy"
        (extra_dir / "digitalis_extra_libmediandk_trampolines.cc").write_text(
            'const KnownTrampoline kExtra[] = {\n'
            '  {"qiv_bad_libm_sym", GetTrampolineFunc<void()>()},\n'
            '  {"qiv_mediandk_only_sym", GetTrampolineFunc<void()>()},\n'
            '};\n',
            encoding="utf-8",
        )
        (extra_dir / "digitalis_extra_libcamera2ndk_trampolines.cc").write_text(
            'const KnownTrampoline kExtra[] = {\n'
            '  {"qiv_bad_libc_sym", GetTrampolineFunc<void()>()},\n'
            '  {"qiv_camera2ndk_only_sym", GetTrampolineFunc<void()>()},\n'
            '};\n',
            encoding="utf-8",
        )
        libm_sup, libm_unsup = collect_lib_symbols(col_bt, "libm", col_nbs)
        libc_sup, libc_unsup = collect_lib_symbols(col_bt, "libc", col_nbs)
        if ("qiv_bad_libm_sym" in libm_sup or "qiv_mediandk_only_sym" in libm_sup
                or "qiv_bad_libm_sym" not in libm_unsup):
            print(
                f"[Digitalis Proxy Audit Self-Test] FAIL libm/libmediandk collision: sup={libm_sup} unsup={libm_unsup}",
                file=sys.stderr,
            )
            return 1
        if ("qiv_bad_libc_sym" in libc_sup or "qiv_camera2ndk_only_sym" in libc_sup
                or "qiv_bad_libc_sym" not in libc_unsup):
            print(
                f"[Digitalis Proxy Audit Self-Test] FAIL libc/libcamera2ndk collision: sup={libc_sup} unsup={libc_unsup}",
                file=sys.stderr,
            )
            return 1

    print(
        f"[Digitalis Proxy Audit Self-Test] PASSED "
        f"(tier1_libs={len(MANDATORY_TIER1_LIBS)}, symbol_rules={len(CRITICAL_SYMBOL_REQUIREMENTS)}, "
        f"fixtures=9/9)"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Audit Digitalis ARM64 NDK proxy coverage.")
    parser.add_argument("--digitalis-dir", type=pathlib.Path, help="Path to frameworks/libs/binary_translation")
    parser.add_argument(
        "--native-bridge-support-dir",
        type=pathlib.Path,
        default=None,
        help="Optional path to frameworks/libs/native_bridge_support (auto-detected beside --digitalis-dir)",
    )
    parser.add_argument("--json-out", type=pathlib.Path, help="Optional JSON report output path")
    parser.add_argument("--self-test", action="store_true", help="Run deterministic positive/negative self-tests")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    if args.digitalis_dir is None:
        parser.error("either --digitalis-dir or --self-test is required")

    report = audit_digitalis_tree(args.digitalis_dir, args.native_bridge_support_dir)
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    if not report["ok"]:
        print("[Digitalis Proxy Audit] FAILED:", file=sys.stderr)
        if report.get("error"):
            print(f"  error: {report['error']}", file=sys.stderr)
        if report["missing_libraries"]:
            print(f"  missing_libraries: {', '.join(report['missing_libraries'])}", file=sys.stderr)
        if report["missing_symbols"]:
            print(f"  missing_symbols: {', '.join(report['missing_symbols'])}", file=sys.stderr)
        return 1

    print(
        f"[Digitalis Proxy Audit] PASSED "
        f"(declared_libs={report['declared_lib_count']}, "
        f"tier1_verified={report['mandatory_tier1_count']}/{report['mandatory_tier1_count']}, "
        f"symbol_rules={len(CRITICAL_SYMBOL_REQUIREMENTS)}/{len(CRITICAL_SYMBOL_REQUIREMENTS)}, "
        f"unsupported_family_members={len(report['unsupported_symbols'])})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
