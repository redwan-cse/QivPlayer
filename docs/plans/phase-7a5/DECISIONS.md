<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 decisions

Status values: `default` (the plan's choice, the owner may change it), `owner` (the agent stops until
the owner fills in the Decided column), `decided` (the owner confirmed it).

| ID | Question | Plan's choice | Why | Status | Decided |
|---|---|---|---|---|---|
| D1 | Branch and PR model | One branch and one draft PR per wave. Merge commits. The agent never merges | Small reviews, and security fixes do not wait for unrelated work | default | |
| D2 | Is Vulkan the default renderer? | No. ANGLE is the default, Vulkan is opt-in until S6.1 to S6.4 pass | #14 blocks the default, and there is no conformance or real-app proof yet | decided | 2026-12-13: Accepted. ANGLE is the default and Vulkan is opt-in until S6.1 to S6.4 pass; owner decides the switch back at S6.5. |
| D3 | What identifies an app to the host? | uid and tgid reported by the guest kernel on context create. Quotas per uid | The driver already reports tgid. The kernel is the only party that can vouch for a process | default | |
| D4 | How is ColorBuffer access controlled? | A 128-bit host token in the gralloc handle | It follows the buffer through binder with no extra calls | default | |
| D5 | Which Vulkan version is reported? | The highest fully backed, capped at 1.2 while apps share one host device | 1.3 requires `bufferDeviceAddress`, which is a cross-app read on a shared device | decided | 2026-12-13: Confirmed. Report 1.2 while apps share one host device. |
| D6 | Which `VkDriverId`? | Keep the current non-preset value. Do not report a hardware vendor's ID by default | A registered QivPlayer ID needs a request to Khronos, which is the owner's call | decided | 2026-12-13: Keep the current non-preset `VkDriverId`. No Khronos request now. |
| D7 | Where do nightly hardware gates run? | A scheduled task on the workstation that posts a commit status | A self-hosted runner on a public repository can be handed a pull request's code | default | |
| D8 | What is shipped? | A `user` build signed with the owner's keys through `sign_target_files_apks` | The test keys are public, and the build-tag rewrite is untrue | decided | 2026-12-13: Confirmed. Owner generates and keeps release keys outside repo and CI; run "without the owner" with throwaway keys and stop at Owner section. |
| D9 | Device identities and the Play Store flow | Neutral identity by default. Presets and the Play flow are opt-in | The question is legal, not technical. This default is the reversible one | decided | 2026-12-13: Confirmed. Neutral identity by default; presets and the Play flow are opt-in. |
| D10 | Kernel debug options | KASLR on. `DEBUG_FS`, `USER_NS`, `SELINUX_DEVELOP` off in the shipping kernel. `IKCONFIG_PROC` stays | Android expects `/proc/config.gz`. The others are not needed by a shipping image | default | |
| D11 | DNS and IPv6 | The host's resolver first, 1.1.1.1 as fallback. IPv6 is deferred | Works behind VPNs and corporate DNS | default | |
| D12 | Code signing of the exe | Packages say "unsigned" until a certificate exists | Needs a purchase | decided | 2026-12-13: Confirmed. Packages say "unsigned". No certificate purchase now. |
| D13 | GPU process | Design document in 7A.5, build later | It is a phase of its own | default | |
| D14 | Where do nightly fuzz findings go? | Encrypted to the owner's `age` key. Never a public log or artifact | The repository is public, and a crashing input is a working exploit for a bug that is not fixed yet | decided | 2026-12-13: Confirmed. Owner generates the `age` key pair and commits only the public recipient before W5. |
| D15 | Where do Windows ASan and clang-tidy run? | Local: `clang-cl-relwithdebinfo` (`"~[hw]"`), WSL2 `tools/ci_linux_check.sh`, clang-tidy on `clang-cl-relwithdebinfo`. Hosted: `Windows x64 ASan & Clang-Tidy` job must be `success` on the exact commit | LLVM 19.1.5 ASan binaries crash before `main()` on this Windows 11 host; `CI Gate` accepts skipped jobs, so the Windows ASan job itself must be inspected | decided | 2026-12-13: Accepted. Inspect `Windows x64 ASan & Clang-Tidy` directly; if skipped, write "not run", not pass. Local crash logged in `FOLLOW-UPS.md`. |

## Log

Add a dated line whenever a decision changes or the source forces a deviation from the plan.

- 2026-12-12: packet prepared against `cb568c0`.
- 2026-12-12: D14 added while writing W5. The owner step is to generate the key pair and commit the
  public recipient as `.github/fuzz-artifact-recipient.txt`.
- 2026-12-13: Owner decisions recorded (`decided`): D2 (ANGLE default until S6.1-S6.4; switch back decided at S6.5), D5 (Vulkan 1.2 cap), D6 (keep non-preset `VkDriverId`), D8 (owner-managed keys; throwaway dry run only), D9 (neutral identity default; presets and Play flow opt-in), D12 (`unsigned` packages), D14 (owner generates `age` key pair).
- 2026-12-13: Pre-flight correction #1 (hardware gates and `run_hw_nightly.ps1`): set `QIV_REQUIRE_PHASE7A_HW=1`, `QIV_REQUIRE_PHASE5_GAMING=1` and `QIV_REQUIRE_PHASE6H_HW=1` everywhere hardware gates are listed; write a Catch2 JUnit report per filter and fail when any test is skipped or zero tests ran; use `powershell.exe` and keep the script valid for Windows PowerShell 5.1.
- 2026-12-13: Pre-flight correction #2 (D15, local Windows ASan & clang-tidy): run `clang-cl-relwithdebinfo` (`"~[hw]"`), WSL2 `tools/ci_linux_check.sh` and clang-tidy on `clang-cl-relwithdebinfo` locally; require hosted `Windows x64 ASan & Clang-Tidy` job `success` on the exact commit (if skipped, record "not run"); log the local LLVM 19.1.5 `interception_win` crash in `FOLLOW-UPS.md`.
- 2026-12-13: Pre-flight correction #3 (`snippets/fuzz-nightly.yml`): copy the apt install step from `.github/workflows/ci.yml`, including the `spirv-tools-dev` / `spirv-tools` fallback.
- 2026-12-13: Pre-flight correction #4 (S2.3 `completed_serial()`): check the lock contract across `vulkan_sync_thread.hpp`, `vulkan_backend.cpp` and the two serial-0 call sites in `vulkan_cmd_replay.cpp`, prove reachability with a two-thread test through real call paths before changing the watermark, and report whether any exposure is in-flight GPU work or an unrun host callback.
- 2026-12-13: Pre-flight correction #5 (S2.7 failed/pending copy semantics): keep the merged SurfaceFlinger failed-frame drop test (`try_resolve_egl_image` returns `nullptr` and counts once); no consumer waits, pending gets the same `nullptr` answer, and `read_color_buffer` returns last complete contents without waiting or fails as today.
- 2026-12-13: Pre-flight correction #6 (S3.4 Berberis pcache): fix description to hot-PC profile cache (squatting/metadata/unbounded-write risk, not translated code execution); capture private dir in native bridge `initialize()` and use it in `LoadGuestLibrary()`; replace cache-key item with executable-range offset check; add missed test/policy/README files and require `run-as` in HW tests so they work on `user` builds.
- 2026-12-13: Pre-flight correction #7 (S3.5 split): split into S3.5a (`user` lunch target, boot, `adbd`/`/qiv_host_adb_key` and root-gate audit, plus PR report on `OVERRIDE_TARGET_FLATTEN_APEX` and whether `build_aosp16.sh` repacks EROFS or copies `system.img`) and S3.5b (signing pipeline with throwaway keys and certificate scan).
- 2026-12-13: Pre-flight correction #8 (S4.7 ANGLE dev staging): add a CMake post-build copy of staged ANGLE DLLs next to `qivplayer.exe` and `qiv_host_tests.exe` from a configure-time directory (skipped when unset); keep `QIV_DEV_ANGLE_FALLBACK` OFF in the release preset and have `package_release.ps1` refuse a build tree with it ON.
- 2026-12-13: Pre-flight correction #9 (S6.5 close-out cleanup): also remove `.agents/rules/phase-7a5-guardrails.md` and `.agents/skills/phase-7a5-story-loop/` at phase close-out.
- 2026-12-13: Pre-flight correction #10 (W2 pacing): do not cut W2 scope; if S2.5, S2.6 or S2.9 gets too big for one review, split the story and log the split in `PROGRESS.md`.
