#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Fail when the device makefile declares a feature XML without a complete evidence row."""

from __future__ import annotations

import pathlib
import re
import sys

FEATURE_COPY = re.compile(
    r"(?:frameworks/native/data/etc|device/qiv/qivplayer)/"
    r"((?:handheld_core_hardware|android\.(?:hardware|software)\.[A-Za-z0-9_.\-]+)\.xml)\s*:"
)


def declared(makefile_text: str) -> list[str]:
    return sorted(set(FEATURE_COPY.findall(makefile_text)))


def evidenced(tsv_text: str) -> set[str]:
    names: set[str] = set()
    for number, line in enumerate(tsv_text.splitlines(), start=1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        cells = [cell.strip() for cell in line.split("\t")]
        if len(cells) != 4 or not all(cells):
            raise SystemExit(
                f"feature_evidence.tsv line {number}: expected 4 non-empty tab-separated columns"
            )
        if cells[0] == "file" and number == 1:
            continue
        if cells[0] in names:
            raise SystemExit(f"feature_evidence.tsv line {number}: duplicate entry {cells[0]}")
        names.add(cells[0])
    return names


def main(makefile: str, evidence: str) -> int:
    mk_path = pathlib.Path(makefile)
    ev_path = pathlib.Path(evidence)
    if not mk_path.is_file():
        print(f"makefile not found: {mk_path}", file=sys.stderr)
        return 2
    if not ev_path.is_file():
        print(f"evidence file not found: {ev_path}", file=sys.stderr)
        return 2

    want = declared(mk_path.read_text(encoding="utf-8"))
    have = evidenced(ev_path.read_text(encoding="utf-8"))
    missing = [name for name in want if name not in have]
    extra = sorted(have - set(want))
    for name in missing:
        print(f"no evidence for declared feature file: {name}", file=sys.stderr)
    for name in extra:
        print(f"stale evidence row not declared in makefile: {name}", file=sys.stderr)
    if missing or extra:
        return 1
    print(f"[QivPlayer Feature Evidence] PASSED ({len(want)} declared feature XMLs evidenced)")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <makefile> <feature_evidence.tsv>", file=sys.stderr)
        sys.exit(2)
    sys.exit(main(sys.argv[1], sys.argv[2]))
