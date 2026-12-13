<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# W0: Setup and guardrails

**Branch:** `feat/phase-7a5-w0-setup`. **Issues:** parts of #7, #9, #14. **Touches guest:** no.

This wave is small on purpose. It should merge within a day, so that every later wave starts from a
repository whose required checks always report.

### S0.1 Preflight and baseline

**Do:**

- [ ] Record in `PROGRESS.md`, Baseline section: `git rev-parse HEAD`, that `git status --porcelain`
      is empty, Windows build, GPU model and driver version, `clang-cl --version`, whether WSL2 and
      Docker are available, whether `gh auth status` succeeds.
- [ ] Run the host build with warnings as errors (`clang-cl-relwithdebinfo`), the `~[hw]` tests,
      `clang-tidy` on `clang-cl-relwithdebinfo`, `clang-cl-asan` compile check, and
      `tools/ci_linux_check.sh` in WSL2 (commands are in the master plan; per D15, Windows ASan
      execution is verified via the hosted `Windows x64 ASan & Clang-Tidy` job on the exact commit).
- [ ] Hardware gates: run the single D16 hardware gate command block from the master plan (every
      `[hw]` test except `[soak]`, all 9 non-soak switches set, per-filter JUnit validation), only
      if you can show that the staged development image was built from the current `main`. If you
      cannot show it, do not guess. Mark them "not run" and ask the owner.
- [ ] Do not modify the staged image, the owner's instances, or a running `qivplayer.exe`.

**Done when:** the Baseline table is filled in, and every check that did not run says why.

### S0.2 Roadmap rows and tracker

**Files:** Modify `README.md` and `docs/BETA_STATUS_AND_BACKLOG.md`.

**Why:** both documents go from Phase 7A straight to Phase 7B. Phase 7A.5 has to exist in the
roadmap, with an exit gate, before work is tracked against it.

**Do:**

- [ ] Add a Phase 7A.5 (Hardening) row between 7A and 7B in both documents. Link the plan, the
      design and `ISSUE-MAP.md`. Status: in progress.
- [ ] State in the 7B row that it starts on the ABI that 7A.5 fixes.
- [ ] Correct the "zero-copy swapchain present" wording wherever it appears: it is zero CPU readback
      with one GPU copy per frame (from #14).

**Done when:** a reader of either document can see what 7A.5 is, what closes it, and that 7B waits.

### S0.3 Required checks report on every pull request (#7)

**Files:** Modify `.github/workflows/ci.yml` and `.github/workflows/codeql.yml`.

**Why:** `main` now requires `CI Gate`, `CodeQL (C/C++ Windows x64)` and `CodeQL`. But `ci.yml` has
`paths-ignore` for `docs/**` and `**.md`, and `codeql.yml` lists `paths`. A pull request that changes
only documentation starts neither workflow, so the required checks never appear and the pull request
can never merge. The close-out pull request of this phase is exactly that kind.

**Do:**

- [ ] `ci.yml`: remove `paths-ignore` from the `pull_request` trigger. The `changes` job already
      decides which heavy jobs run, and the `CI Gate` job accepts skipped jobs.
- [ ] `codeql.yml`: remove `paths` from the `pull_request` trigger. The `CodeQL` result check only
      appears when an analysis is uploaded, so the analysis has to run on every pull request.
- [ ] Leave the `push` triggers as they are.

**Example:**

```yaml
on:
  push:
    branches: [main]
    paths-ignore:
      - 'docs/**'
      - '**.md'
  pull_request:
    branches: [main]      # no path filter: required checks must always report
  workflow_dispatch:
```

**Verify:** the YAML lint step in CI passes. On the first documentation-only push to any later wave
branch with an open pull request, all three required checks appear. Record that run in `PROGRESS.md`.

**Done when:** a documentation-only pull request shows all three required checks.

### S0.4 Vulkan opt-in until the proof gate (#9, #14)

**Decision:** D2. If the owner changed D2 to keep Vulkan as the default, skip this story and say so
in `PROGRESS.md`.

**Files:** find where the host creates `vulkan_backend` and chooses the renderer (start in
`host/app/main.cpp`), the option parsing next to it, the tests that assert the default, `README.md`.

**Why:** #14 blocks making Vulkan the default, and there is no conformance run or real app behind
it yet. Until S6.1 to S6.4 pass, a user should get ANGLE unless they ask for Vulkan.

**Do:**

- [ ] Write a failing unit test: with no renderer option, the parsed options select ANGLE.
- [ ] Make ANGLE the default. Keep or add one explicit option that selects Vulkan. Do not remove the
      automatic fallback to ANGLE when Vulkan is unavailable.
- [ ] `append_gfx_sku_cmdline` already derives the SKU from whether the Vulkan backend exists. Check
      that it still follows the renderer that is actually active.
- [ ] Make the `[phase7a][hw]` gate ask for Vulkan explicitly, so it keeps testing the Vulkan path.
- [ ] README: describe Vulkan as a preview that is opt-in until the 7A.5 proof gate.

**Verify:**

```powershell
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell],[telemetry]"
$env:QIV_REQUIRE_PHASE7A_HW = '1'
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase7a][hw]" -r console -r "junit::out=$env:TEMP\qiv-hw-phase7a.xml"
```
Check the JUnit report (`tests > 0` and `skipped == 0`; do not rely on exit code alone).

Expected: the new default test passes. The hardware gate still reports Vulkan submissions greater
than zero. A default boot reports no `android.hardware.vulkan.*` feature in `pm list features`.

**Done when:** default is ANGLE, opt-in Vulkan still passes its gate, README says so.

### W0 gate

Run the wave gate from the master plan (`docs/plans/2026-12-12-phase-7a5-hardening.md`). W0 does
not touch the guest, so no image rebuild. Per decision D16, run the master plan's single D16
hardware gate command block (every `[hw]` test except `[soak]`, all 9 non-soak switches set,
per-filter JUnit validation, plus the S0.4 isolated CLI boot check). The four W0 core gates
(`[phase7a][hw]`, `[phase5][hw]`, `[phase6h][gpu][hw]`, `[phase6g][multiwindow][hw]`) must pass;
stop and report any other failure without fixing it first. Open the draft pull request, put the
baseline and the evidence table in its description, and stop.
