#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Fail when a workflow Action, CMake FetchContent GIT_TAG, or Dockerfile FROM is not pinned by hash."""

from __future__ import annotations

import pathlib
import re
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent

USES_RE = re.compile(r"^\s*(?:-\s*)?uses:\s*([^\s#]+)", re.MULTILINE)
PINNED_ACTION_RE = re.compile(
    r"^[A-Za-z0-9_.\-]+/[A-Za-z0-9_.\-]+(?:/[^@\s]+)?@[0-9a-f]{40}$"
)
CMAKE_GIT_TAG_RE = re.compile(r"^\s*GIT_TAG\s+([^\s#]+)", re.MULTILINE)
HEX40_RE = re.compile(r"^[0-9a-f]{40}$")
DOCKER_FROM_RE = re.compile(r"^\s*FROM\s+(?:--[^\s]+\s+)*([^\s#]+)", re.MULTILINE)
DOCKER_DIGEST_RE = re.compile(r"@sha256:[0-9a-f]{64}$")


def is_pinned_action(ref: str) -> bool:
    if ref.startswith("./"):
        return True
    if ref.startswith("docker://"):
        return DOCKER_DIGEST_RE.search(ref) is not None
    return PINNED_ACTION_RE.match(ref) is not None


def check_workflow_file(path: pathlib.Path, bad: list[str]) -> int:
    count = 0
    for ref in USES_RE.findall(path.read_text(encoding="utf-8")):
        count += 1
        if not is_pinned_action(ref):
            bad.append(f"action not pinned to a 40-char commit: {path}: {ref}")
    return count


def check_cmake_pins(cmake_path: pathlib.Path, bad: list[str]) -> int:
    if not cmake_path.is_file():
        return 0
    count = 0
    for tag in CMAKE_GIT_TAG_RE.findall(cmake_path.read_text(encoding="utf-8")):
        count += 1
        if not HEX40_RE.match(tag):
            bad.append(f"CMake GIT_TAG not pinned to a 40-char commit: {cmake_path}: {tag}")
    return count


def check_dockerfile_pins(dockerfile_path: pathlib.Path, bad: list[str]) -> int:
    if not dockerfile_path.is_file():
        return 0
    count = 0
    for image in DOCKER_FROM_RE.findall(dockerfile_path.read_text(encoding="utf-8")):
        if image.lower() == "scratch":
            continue
        count += 1
        if not DOCKER_DIGEST_RE.search(image):
            bad.append(f"Dockerfile FROM not pinned by sha256 digest: {dockerfile_path}: {image}")
    return count


def main(argv: list[str]) -> int:
    bad: list[str] = []
    if argv:
        action_count = 0
        for arg in argv:
            p = pathlib.Path(arg)
            if p.is_dir():
                for wf in sorted(p.glob("*.y*ml")):
                    action_count += check_workflow_file(wf, bad)
            else:
                action_count += check_workflow_file(p, bad)
        cmake_count = 0
        docker_count = 0
    else:
        wf_dir = REPO_ROOT / ".github" / "workflows"
        action_count = 0
        for wf in sorted(wf_dir.glob("*.y*ml")):
            action_count += check_workflow_file(wf, bad)
        cmake_count = check_cmake_pins(REPO_ROOT / "CMakeLists.txt", bad)
        docker_count = check_dockerfile_pins(REPO_ROOT / "tools" / "aosp_docker" / "Dockerfile", bad)

    if bad:
        for line in bad:
            print(f"not pinned: {line}", file=sys.stderr)
        return 1

    print(
        f"[QivPlayer Supply-Chain Pins] PASSED "
        f"(workflow_uses={action_count}, cmake_git_tags={cmake_count}, docker_froms={docker_count})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
