<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# W5: Process and supply chain

**Branch:** `feat/phase-7a5-w5-supply-chain`. **Issues:** #7, #19. **Touches guest:** no.

Read section 10 of the design first. Two rules shape this wave, and both come from the repository
being public:

- Nothing on the owner's workstation accepts work from GitHub (D7). The workstation fetches `main`
  and posts a result. It never runs a pull request's code on request.
- A crashing fuzz input is a working exploit for a bug that is not fixed yet. It never goes into a
  public log or a public artifact (D14).

### S5.1 Nightly fuzzing with a kept corpus and coverage (#7)

**Decision:** D14. The owner generates an `age` key pair and commits the public recipient as
`.github/fuzz-artifact-recipient.txt`. Until that file exists the workflow fails at its first step
and says "not armed".

**Files:** Create `.github/workflows/fuzz-nightly.yml` (start from
`docs/plans/phase-7a5/snippets/fuzz-nightly.yml`) and `tools/fuzz_coverage.sh`. Modify
`tools/ci_linux_check.sh` (a mode that only builds the fuzzers, and quiet output in CI).

**Why:** pull request CI fuzzes for a minute from an empty corpus. Nothing runs longer, nothing
keeps what a run learned, and nobody knows how much of the decoder the fuzzers reach.

**Do:**

- [ ] The workflow runs on a schedule and on manual dispatch, on a hosted runner, with
      `contents: read` and no secrets.
- [ ] Both fuzzers: the fast one against the mock driver, and the oracle of S2.9. One hour each to
      start with.
- [ ] Corpus: restore the newest cache, fuzz, save under a new key. The checked-in seeds are always
      an input directory, so a lost cache costs time and nothing else.
- [ ] Output: fuzzer output goes to a file, not to the job log. The log shows the run statistics
      and a pass or fail line. On a finding, the crash files and the output are encrypted to the
      owner's recipient and uploaded, and the job fails.
- [ ] Apply the same output rule to the 60 second run in pull request CI: in CI the script prints a
      pass or fail line and tells the developer to reproduce locally.
- [ ] Coverage: `tools/fuzz_coverage.sh` builds with source-based coverage, replays the corpus, and
      prints line coverage for `vulkan_wire_decoder.cpp`, `vulkan_cmd_replay.cpp` and
      `vulkan_resource_table.cpp` into the job summary. Percentages only.
- [ ] The workflow does not open issues. A finding is handled by the owner in private until it is
      fixed. The fix then lands with its input in `regressions/`.
- [ ] Note for the owner in the pull request: GitHub disables scheduled workflows after 60 days
      without repository activity.

**Example:** `snippets/fuzz-nightly.yml`. Every `REPLACE_` value in it must be resolved (S5.3).

**Verify:** run the workflow once by hand with a short duration. Expected before the owner's key
exists: it fails at "Armed?" with the "not armed" message. Expected after: both fuzzers run, the
corpus cache is saved, and the summary shows the three coverage numbers.

**Done when:** the workflow is merged, a manual run behaves as described, and the owner step is
handed over.

### S5.2 Nightly hardware gates as a commit status (#7)

**Decision:** D7. The owner registers the scheduled task and supplies the token. You do not register
tasks on the workstation and you do not create tokens.

**Files:** Create `tools/run_hw_nightly.ps1` (start from
`docs/plans/phase-7a5/snippets/run_hw_nightly.ps1`) and `docs/OPERATIONS-NIGHTLY.md`.

**Why:** the hardware gates are the only tests that boot a guest, and they run only when someone
remembers. Hosted runners have no WHPX and no GPU. A self-hosted runner on a public repository can be
handed a pull request's code, so it is not an option.

**Do:**

- [ ] The script works in its own clone, never in the development checkout. It fetches `main`,
      checks the tree is clean, builds, sets all 9 non-soak `QIV_REQUIRE_*` environment variables,
      runs the complete D16 `[hw]~[soak]` filter list from the master plan (plus `[phase7a5][hw]`
      once present) with per-filter Catch2 JUnit reports, fails if any filter exits non-zero, runs
      zero tests, or skips any test outside D16's optional-GMS skip allow-list
      (`[phase6a][gms][hw]`, `[phase6b][gms][hw]`), and posts one commit status with the context
      `hw-gates/nightly`. Keep the script valid for Windows PowerShell 5.1 (`powershell.exe`).
- [ ] It never stops a `qivplayer.exe` and never touches the owner's instances. If an instance is
      running it posts "skipped" with state `error` and exits: the limits it measures would be
      disturbed anyway.
- [ ] It runs only against a staged image that matches the commit: compare the image manifest's
      commit (S5.4) with `main`, and skip with a clear status when `guest/` or `common/` changed
      since. Until S5.4 lands, take the image commit from a parameter.
- [ ] A switch that does everything except post, for a dry run.
- [ ] Logs stay on the workstation. The status text is one line and holds no paths, no user names
      and no test output.
- [ ] `docs/OPERATIONS-NIGHTLY.md`: how to create the clone, the token (fine-grained, this
      repository only, commit statuses read and write, nothing else), the `Register-ScheduledTask`
      command, how to read a red night, and how to turn it off.
- [ ] The scheduled copy of the script lives outside the clone, so a checkout cannot change a
      script that is running.

**Example:** `snippets/run_hw_nightly.ps1`.

**Owner:**

- [ ] Create the clone and the token, register the task, and confirm the first status on `main`.

**Verify:** run the script with the dry-run switch on the workstation. Expected: it builds, runs the
gates, prints the status it would post, and posts nothing. With an instance of QivPlayer open:
it prints "skipped" and stops nothing.

**Done when:** the script and the operations page are merged, the dry run is in the evidence table,
and the owner steps are handed over with exact commands.

### S5.3 Pin Actions, tools and fetched sources by hash (#19)

**Files:** Modify `.github/workflows/ci.yml`, `.github/workflows/codeql.yml`,
`.github/workflows/fuzz-nightly.yml`, `.github/dependabot.yml`, the CMake files that fetch sources,
the Gitleaks download step, `tools/build_aosp16.sh` if it names a container image. Create
`tools/check_actions_pinned.py`. Modify `tools/ci_linux_check.sh` or the hygiene job to run it.

**Why:** the workflows use `actions/checkout@v7`, `dorny/paths-filter@v4`, `actions/cache@v6`,
`actions/upload-artifact@v7` and `github/codeql-action@v4` by tag. A tag can be moved to different
code. The Gitleaks binary is downloaded and run with no checksum. The job that would be changed is
the one that gates every merge.

**Do:**

- [ ] Failing check first: `tools/check_actions_pinned.py` reports every `uses:` that is not a
      40-character commit.
- [ ] Resolve each tag to its commit with `gh api`, and follow annotated tags to the commit they
      point at. Write the commit in `uses:` and the version in a trailing comment. Never type a
      commit hash from memory.
- [ ] Dependabot updates pinned Actions and keeps the version comment. Check that `dependabot.yml`
      covers the `github-actions` ecosystem.
- [ ] Gitleaks: pin the SHA-256 of the archive for the version in use, taken from the checksum file
      of that release, and verify before unpacking.
- [ ] Sources fetched by CMake: a commit hash for git sources, a `URL_HASH` for archives.
- [ ] A container image, if the Android build uses one, is named by digest.
- [ ] The Android sources are pinned by S5.4's manifest. The kernel tarball was pinned in S3.3.

**Example (not compiled):**

```yaml
# Before
      - uses: actions/checkout@v7
# After: the commit comes from `gh api`, the comment keeps the version readable
      - uses: actions/checkout@REPLACE_WITH_COMMIT_SHA   # v7.x.y
```

```bash
# Resolve a tag to a commit. An annotated tag points at a tag object first.
ref="$(gh api repos/actions/checkout/git/ref/tags/v7 --jq '.object')"
if [[ "$(jq -r .type <<<"${ref}")" == "tag" ]]; then
    gh api "repos/actions/checkout/git/tags/$(jq -r .sha <<<"${ref}")" --jq '.object.sha'
else
    jq -r .sha <<<"${ref}"
fi
```

```python
#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Fail when a workflow uses an Action that is not pinned to a full commit."""
import pathlib
import re
import sys

USES = re.compile(r"^\s*(?:-\s*)?uses:\s*([^\s#]+)", re.MULTILINE)
PINNED = re.compile(r"^[A-Za-z0-9_.\-]+/[A-Za-z0-9_.\-]+(?:/[^@\s]+)?@[0-9a-f]{40}$")


def is_pinned(ref: str) -> bool:
    if ref.startswith("./"):
        return True                                   # an Action in this repository
    if ref.startswith("docker://"):
        return "@sha256:" in ref
    return PINNED.match(ref) is not None


def main() -> int:
    bad = []
    for path in sorted(pathlib.Path(".github/workflows").glob("*.y*ml")):
        for ref in USES.findall(path.read_text(encoding="utf-8")):
            if not is_pinned(ref):
                bad.append(f"{path}: {ref}")
    for line in bad:
        print(f"not pinned to a commit: {line}", file=sys.stderr)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
```

**Verify:** `python tools/check_actions_pinned.py` exits 0, and exits 1 when you change one pin back
to a tag. CI is green on the pull request, which proves that every pinned commit exists.

**Done when:** every external input of CI is named by hash, and CI fails if one is not.

### S5.4 Image manifest, package manifest, signing hook (#19, #10)

**Decision:** D12 for the certificate. Without one, packages say "unsigned".

**Files:** Modify `tools/build_aosp16.sh` (write the manifest), the host code that opens the images
(preflight), `tools/package_release.ps1`, the hardware tests that need the image flavour, and
`tools/run_hw_nightly.ps1`. Test: `host/tests/` (a manifest parser test).

**Why:** the Android images are built by hand outside CI. Nothing records which commit, which
sources or which keys produced the image a host boots. After W1 and W2 a host and an image that do
not match fail closed, and the user sees a black window. And a package gives no way to check what is
in it.

**Do:**

- [ ] `build_aosp16.sh` writes `IMAGE_MANIFEST.json` next to the images: the repository commit and
      whether the tree was dirty, the flavour and lunch target, the hash of the pinned source
      manifest (`repo manifest -r`), the kernel version with its tarball and config hashes, how the
      image was signed and the certificate fingerprints, whether verified boot is on, the SHA-256 of
      every image file, and the ABI versions of section 11 of the design.
- [ ] The ABI values are read from the headers at build time. They are not typed into the script.
- [ ] Host preflight: before the VM starts, read the manifest and compare the ABI values with the
      ones the host was built with. On a mismatch, stop with a message that names the interface,
      both values and the image's commit. A missing manifest is a mismatch.
- [ ] The manifest is for traceability. It is not a security boundary: whoever can replace an image
      can replace the manifest. Say that in the code comment.
- [ ] Hardware tests read the flavour from the manifest (this replaces the temporary parameter of
      S3.5a/S3.5b), and the nightly script reads the commit from it.
- [ ] `package_release.ps1` writes `PACKAGE_MANIFEST.json`: the repository commit, every file with
      its SHA-256, the ANGLE pins used, the image manifest's hash, and `signed: true` or `false`.
- [ ] Signing hook: when a certificate thumbprint is configured, sign the executables with
      `signtool`, timestamp them, and verify. When it is not, put `unsigned` in the package name and
      the manifest. Never sign with a test certificate.
- [ ] A package is not a release. Building one publishes nothing.

**Example (not compiled):**

```json
{
  "schema": 1,
  "repo_commit": "<40 hex>",
  "repo_dirty": false,
  "flavour": "dev",
  "lunch_target": "qivplayer_x86_64-bp4a-userdebug",
  "aosp_manifest_sha256": "<64 hex>",
  "kernel": { "version": "6.1.193", "flavour": "dev", "tarball_sha256": "<64 hex>", "config_sha256": "<64 hex>" },
  "signing": { "kind": "aosp-test-keys", "cert_sha256": ["<64 hex>"], "verified_boot": "off" },
  "abi": { "asg": 2, "vk_wire": 0, "vk_opcode_hash": "0x0", "gralloc_handle_ints": 12, "render_control_sha256": "<64 hex>" },
  "images": { "system.img": "<64 hex>", "vendor.img": "<64 hex>", "kernel": "<64 hex>" },
  "built_at_utc": "2026-12-12T00:00:00Z"
}
```

```cpp
struct ImageAbi {
    uint32_t asg = 0u;
    uint32_t vk_wire = 0u;
    uint64_t vk_opcode_hash = 0ULL;
    uint32_t gralloc_handle_ints = 0u;
};

// Empty when the image matches. Otherwise the text to show the user.
[[nodiscard]] std::string abi_mismatch(const ImageAbi& image, const ImageAbi& host, std::string_view image_commit) {
    const auto line = [&](std::string_view what, uint64_t have, uint64_t want) {
        return std::format("This Android image does not match this QivPlayer build: {} is {} in the image "
                           "(built from {}), and this build needs {}.", what, have, image_commit, want);
    };
    if (image.asg != host.asg) { return line("the graphics control ring version", image.asg, host.asg); }
    if (image.vk_wire != host.vk_wire) { return line("the Vulkan wire version", image.vk_wire, host.vk_wire); }
    if (image.vk_opcode_hash != host.vk_opcode_hash) { return line("the Vulkan opcode table", image.vk_opcode_hash, host.vk_opcode_hash); }
    if (image.gralloc_handle_ints != host.gralloc_handle_ints) { return line("the buffer handle size", image.gralloc_handle_ints, host.gralloc_handle_ints); }
    return {};
}
```

**Verify:** `qiv_host_tests.exe "[app][manifest]"`: a matching manifest passes, each single mismatch
produces its message, and a missing file is refused. Build a package and check that the hashes in
`PACKAGE_MANIFEST.json` equal `Get-FileHash` of the files.

**Done when:** every image and every package says what it was built from, and a mismatched pair
tells the user what is wrong.

### S5.5 W5 gate (#7, #19)

**Do:**

- [ ] CI and CodeQL are green on the wave head with every Action pinned.
- [ ] `tools/check_actions_pinned.py` and `tools/check_feature_evidence.py` run in CI.
- [ ] One manual run of the nightly fuzz workflow, with its result.
- [ ] The dry run of the nightly hardware script, with its output.
- [ ] A package built from the wave head, with its manifest.
- [ ] The owner steps of S5.1, S5.2 and S5.4 are listed in the pull request with exact commands.
- [ ] This wave changed no guest code. Per D16, run the single D16 hardware gate command block from
      `docs/plans/2026-12-12-phase-7a5-hardening.md` (`$IncludeSoak = $false`, plus `[phase7a5][hw]`
      if present) if the staged image matches, or mark the image-dependent filters "not run" with
      the reason.

**Done when:** the wave gate in the master plan passes on the wave head, the draft pull request has
the evidence table, and you have stopped for the owner.
