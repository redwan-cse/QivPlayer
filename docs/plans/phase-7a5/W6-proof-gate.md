<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# W6: Proof gate and close-out

**Branch:** `feat/phase-7a5-w6-proof`. **Issues:** all 19. **Touches guest:** no.

Read section 13 of the design first. This wave adds almost no product code. It produces evidence,
and it is where the phase can still fail. A failed proof is a result: report it, fix the cause in
the wave that owns it, and come back. Do not weaken a check to get through.

Results go in `docs/plans/phase-7a5/PROOF.md`, one section per story, each bound to a commit and an
image manifest.

### S6.1 dEQP-VK subset (#9)

**Files:** Create `tools/run_deqp_subset.ps1` and `docs/plans/phase-7a5/PROOF.md`.

**Why:** the Vulkan version and feature claims have only ever been checked by the project's own
tests. The `info` group of the Khronos conformance suite checks exactly what S2.8 claims, and the
smoke group proves that the basic paths work on a real driver.

**Do:**

- [ ] Build dEQP from `external/deqp` in the AOSP tree, at the revision the image was built from.
      Find the module and package names in its build files. Do not download a prebuilt dEQP.
- [ ] Run on the development image with Vulkan enabled: `dEQP-VK.info.*` and
      `dEQP-VK.api.smoke.*`, each with its own log file.
- [ ] Count the results by status code. Record the host GPU model and driver version next to them.
- [ ] `dEQP-VK.info.device_mandatory_features` must pass. If it fails, either a feature is not
      backed or the list in S2.8 is wrong. Fix it, or let S2.8's function report a lower version.
      Never waive this test.
- [ ] Every other failure gets one line: the case, the first line of its failure, and whether the
      cause is the decoder, the ICD or the host driver. Decoder and ICD causes are fixed before the
      phase closes.
- [ ] During the run: no poisoned session, no host error, and the compositor keeps presenting.
- [ ] Do not declare a dEQP level feature on the strength of this subset. That is item 9 of
      `FOLLOW-UPS.md`.

**Example (not compiled):**

```powershell
# tools/run_deqp_subset.ps1 (shape only: check the package name and the log path on the device)
$cases = @{ info = 'dEQP-VK.info.*'; smoke = 'dEQP-VK.api.smoke.*' }
foreach ($name in $cases.Keys) {
    $remote = "/sdcard/Download/deqp-$name.qpa"
    $cmd = "deqp --deqp-case=$($cases[$name]) --deqp-log-filename=$remote"
    adb -s $Serial shell am start -W -n com.drawelements.deqp/android.app.NativeActivity -e cmdLine "'$cmd'"
    Wait-DeqpExit -Serial $Serial -TimeoutSeconds 1800
    adb -s $Serial pull $remote (Join-Path $OutDir "deqp-$name.qpa")
    Select-String -Path (Join-Path $OutDir "deqp-$name.qpa") -Pattern 'StatusCode="(\w+)"' -AllMatches |
        ForEach-Object { $_.Matches } | Group-Object { $_.Groups[1].Value } |
        Select-Object Name, Count
}
```

**Verify:** the two result tables are in `PROOF.md`, with the commit, the image manifest hash and the
GPU. `device_mandatory_features` shows Pass.

**Done when:** the mandatory-features test passes for the version the guest reports, and every other
failure is explained.

### S6.2 Three real Vulkan apps (#9)

**Files:** Modify `docs/plans/phase-7a5/PROOF.md`. The owner may substitute any of the apps.

**Why:** tests written by the people who wrote the decoder share its blind spots. Three apps written
by others, using three different engines or styles, do not.

**Do:**

- [ ] Suggested set, all openly licensed and built for x86_64 or arm64: a sample from the Khronos
      Vulkan-Samples repository, a set of the Sascha Willems Vulkan examples, and an exported demo
      from the Godot engine using its Vulkan renderer. Record each app's source, version, licence
      and ABI. 32-bit ARM builds wait for Phase 7B.
- [ ] For each app, 60 seconds of running with Vulkan enabled: frames are presented, the picture is
      what the app draws (a screenshot from the host, compared by eye and attached to the pull
      request, not committed), the session is not poisoned, the host log has no error, and the
      second app on screen keeps its frame rate.
- [ ] Record the `apiVersion` each app asked for and the extensions it enabled. An app that needs
      something the guest does not report is a finding for S2.8, not a reason to report more.
- [ ] You may record these sessions for the local fuzz corpus on the workstation. Do not commit
      recordings of third-party apps.
- [ ] If an app fails, find out why before choosing a replacement. A failing real app is the most
      useful result this phase can produce.

**Owner:**

- [ ] Confirm the three apps, or name others. Look at the three screenshots.

**Verify:** three rows in `PROOF.md`: app, version, commit, image, result, notes.

**Done when:** three apps the project did not write render correctly, or the reasons they do not are
written down and assigned.

### S6.3 Fuzz budget met (#6)

**Files:** Modify `docs/plans/phase-7a5/PROOF.md` and `PROGRESS.md` (the oracle findings table).

**Why:** #6 closes on evidence that the decoder no longer forwards invalid Vulkan, and the only
evidence that scales is the oracle of S2.9 running for long enough.

**Do:**

- [ ] The budget, on commits that contain all of W2: seven nights of the nightly workflow in a row
      with no finding, or 8 CPU-hours of the oracle fuzzer on the workstation's WSL2 on the final
      head with no finding. Say which one you used.
- [ ] Every finding since S2.9 is in one of two states: fixed with a regression input, or waived in
      `WAIVED_VUIDS.txt` with a reason the owner approved. Zero are open.
- [ ] Coverage: report line coverage of `vulkan_wire_decoder.cpp` and `vulkan_cmd_replay.cpp` from
      the corpus. The target is 70 percent of the lines that can run on Linux. If it is lower, list
      the handlers the corpus never reaches and add seeds for them. Do not exclude code to raise the
      number.
- [ ] The fast fuzzer's budget is the same nights. It must be clean too.

**Verify:** the nightly run links or the local run's statistics lines, the findings table with no
open row, and the coverage numbers, all in `PROOF.md`.

**Done when:** the budget is met with zero open findings, and the coverage is reported honestly.

### S6.4 Full gates on the final head, both flavours (all)

**Files:** Modify `docs/plans/phase-7a5/PROOF.md`.

**Why:** each wave was verified on its own head. The phase is claimed for one commit: `main` after
the last wave merged. Evidence from earlier commits does not transfer.

**Do:**

- [ ] Record the commit. Build the kernel and both image flavours from it, each with its manifest.
- [ ] On the development image: the host build with warnings as errors (`clang-cl-relwithdebinfo`),
      the `~[hw]` tests (`skipped == 0`), `clang-tidy` on `clang-cl-relwithdebinfo`, hosted
      `Windows x64 ASan & Clang-Tidy` job `success` on the exact final commit (per D15 — never rely
      on `CI Gate` accepting a skipped job), `tools/ci_linux_check.sh`, and **every `[hw]` test in
      the D16 Hardware Gate Inventory including soak** via the master plan's single D16 command
      block (`$IncludeSoak = $true`, all 10 switches set including `QIV_RUN_SOAK_GATE=1`, and
      `$WaveFilters = @('[phase7a5][hw]')`), with per-filter JUnit reports confirming `tests > 0`,
      `failures == 0`, `errors == 0`, and `skipped == 0` (apart from D16's optional-GMS skip
      allow-list: `[phase6a][gms][hw]` and `[phase6b][gms][hw]`). Per D16, record machine state
      first, run S6.4 in the quiet state from the start with **no reruns**, list Phase 4's
      `boot_completed_sec` next to the Series B quiet median (`11.123 s`), and re-verify the D16
      completeness check (`qiv_host_tests.exe "[hw]" --list-tests` count equals the inventory sum).
- [ ] On the user image: every gate that needs no root, and the checks of S3.7. If the owner has
      generated release keys, the owner runs this on the release-signed image. Otherwise it runs on
      the dry-run image and `PROOF.md` says so.
- [ ] The project limits on both: SELinux enforcing with 0 QivPlayer denials outside the negative
      tests, idle CPU below 1.0 percent, 0 HLT exits, 0 presentation readbacks.
- [ ] A host built at this commit refuses an image from before W1 with the mismatch message of
      S5.4. If no old image was kept, edit one value in a copy of the manifest and show the message.
- [ ] Clean machine: build a package from this commit and run it on a Windows installation that
      never had the development tree. If none is available, use a new local user account with
      `QIV_ANGLE_DIR` unset and the development drive detached, and say which one you used. The
      package boots and renders with the ANGLE it ships.
- [ ] CI and CodeQL are green on this commit.

**Verify:** one evidence table for this commit in `PROOF.md`, in the format of the master plan. Every
row has a result or "not run" with a reason.

**Done when:** every exit condition of section 13 of the design is shown for this one commit, or the
ones that are not are listed for the owner.

### S6.5 Close-out (all)

**Files:** Modify `docs/plans/phase-7a5/ISSUE-MAP.md`, `PROGRESS.md`, `README.md`,
`docs/BETA_STATUS_AND_BACKLOG.md`, `docs/plans/phase-7a5/DECISIONS.md`. This is a documentation-only
pull request: S0.3 made sure its required checks report.

**Do:**

- [ ] Tick each box in `ISSUE-MAP.md` that has evidence, and link the evidence. Leave the others
      unticked.
- [ ] For each issue whose row is fully ticked, add a `Closes #N` line to the pull request
      description. For each issue that is not, write one line saying what is missing. Do not close
      issues by hand.
- [ ] Roadmap rows: Phase 7A.5 with its result and its commit. The Phase 7B row names the ABI
      versions it starts from.
- [ ] D2: put the numbers of S6.1 to S6.4 in front of the owner and recommend whether Vulkan
      becomes the default. The owner decides. The switch is the one from S0.4.
- [ ] `FOLLOW-UPS.md`: update each draft with what this phase learned. The owner files them.
- [ ] Delete `docs/plans/phase-7a5/snippets/` once each example has a real counterpart, and remove
      the temporary Phase 7A.5 agent files `.agents/rules/phase-7a5-guardrails.md` and
      `.agents/skills/phase-7a5-story-loop/`.
- [ ] Final checkpoint in `PROGRESS.md`: what is done, what is open, and the next step for Phase 7B.

**Owner:**

- [ ] Review and merge. Decide D2. File the follow-ups. Close what `Closes` did not.

**Done when:** every one of the 19 issues is either closed by evidence or has a written reason for
staying open, and the owner has the pull request.
