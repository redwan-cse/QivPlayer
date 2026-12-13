<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 6I: GPU tiers v2 and device catalog: Implementation Plan

> For the implementing agent: this plan is approved and closed. Execute it story by story, in
> order, test first. Rules: `.agents/rules/phase-6i-guardrails.md`. Loop:
> `.agents/skills/phase-6i-story-loop/SKILL.md`. Stories: `docs/plans/phase-6i/STORIES.md`.
> Tracker: `docs/plans/phase-6i/PROGRESS.md`. Decisions: `docs/plans/phase-6i/DECISIONS.md`.
> Design: `docs/design/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog-design.md`.

**Goal:** three GPU tiers (Adreno 710, 740, 840) and eight devices replace the five-GPU and
fourteen-device catalog. The neutral "QivPlayer (Default)" entries leave both lists. A new instance
is a Galaxy S23 Ultra with Adreno (TM) 740. A Custom GPU entry is added. The Android image learns
the Adreno 710 and 530. All hardware gates pass on one commit with the rebuilt image.

**Order of phases:** 7A.5 W0 (merged) -> **6I (this plan)** -> 7A.5 W1 to W6 -> 7B (32-bit ARM
translation and 64-bit refinements) -> the Android 10 light image (D19).

**Base:** `main` after pull request #27 is merged. Written against
`3efa9d1b95f88e55190a8eab88d606d1c1761193`. Pull request #27 changes documents only.

**Branch and pull request:** `feat/phase-6i-gpu-catalog-v2`, one draft pull request, merge commit,
merged by the owner.

**Tech:** C++23, clang-cl 19.1.5, CMake and Ninja, Catch2 v3.7.1, Dear ImGui, Windows PowerShell
5.1, WSL2 Ubuntu with Docker for the AOSP 16 image.

## Global constraints

- Scope is closed. See "Not in this phase" in the design.
- GPU presets are identity-only. No preset changes the renderer, a limit, a feature flag or an
  extension list.
- `build_android_launch_plan` is not changed.
- No new `[hw]` test case. `qiv_host_tests.exe "[hw]" --list-tests` stays at 90.
- The live stage directory `..\qiv-deps\stage\aosp16`, the backup
  `..\qiv-deps\stage\pre-w1-cb568c0` and `%LOCALAPPDATA%\QivPlayer\instances` are never written.
- Project limits stay: SELinux enforcing with 0 QivPlayer AVC denials, idle host CPU below 1.0
  percent, 0 HLT exits, 0 presentation CPU readbacks, `/W4 /WX` with 0 warnings, clang-tidy with 0
  warnings, `tools/check_hygiene.py` and `tools/ci_linux_check.sh` green.
- Commits carry `Refs #11`. Nothing in this phase closes an issue.

## Stories and gates

| Step | What | Product code | Stops for the owner |
|---|---|---|---|
| G1 | Start conditions: pull request #27 merged, clean worktree | | Stop if either is false |
| 6I.1 | Preflight and baseline | no | |
| 6I.2 | Catalog v2, migration and identity rules | `host/app/device_presets.*`, `host/app/instance_manager.*`, `host/shell/imgui_overlay.cpp`, `host/app/main.cpp` | |
| 6I.3 | Custom GPU | `host/shell/imgui_overlay.*`, `host/app/main.cpp` | |
| 6I.4 | Guest table rows for Adreno 710 and 530 | `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp` | |
| 6I.5 | Hardware matrices and changed expectations | tests only | |
| 6I.6 | Documents and decision notes | documents only | |
| G2 | Evidence check, then go for the image and the hardware session | | **Yes** |
| 6I.7 | Candidate image | no | |
| 6I.8 | Hardware gate and UI acceptance | no | **Yes**, for the UI acceptance |
| 6I.9 | Close-out | documents only | |
| G3 | Review and merge | | **Yes** |
| Post-merge | Promote the candidate image, take the new backup | | **Owner step** |

One commit per story from 6I.2 to 6I.6. Stories 6I.1, 6I.7, 6I.8 and 6I.9 change only the tracker
and documents.

## Binding data

These values are the plan. The complete catalog files are in `docs/plans/phase-6i/snippets/`.

### GPU presets, in list order

| id | Display name | Vendor | Renderer | Vulkan vendor id | Tier | Chipset | Years |
|---|---|---|---|---|---|---|---|
| `adreno_710` | `Low: Adreno (TM) 710` | `Qualcomm` | `Adreno (TM) 710` | `0x5143` | Low | Snapdragon 6 Gen 3 / 7s Gen 2 | 2023-2025 |
| `adreno_740` | `Medium (Default): Adreno (TM) 740` | `Qualcomm` | `Adreno (TM) 740` | `0x5143` | Medium | Snapdragon 8 Gen 2 | 2022-2023 |
| `adreno_840` | `High: Adreno (TM) 840` | `Qualcomm` | `Adreno (TM) 840` | `0x5143` | High | Snapdragon 8 Elite Gen 5 | 2025-2026 |

`GpuPresetTier` is `{ Low, Medium, High }`. `GpuModelPreset::is_primary_tier` is removed.

### Device presets, in catalog order

| id | Display name | Marketing name | Brand | Manufacturer | Model | Device code | GPU | Tier |
|---|---|---|---|---|---|---|---|---|
| `samsung_s26_ultra` | Samsung Galaxy S26 Ultra (SM-S948B) | Galaxy S26 Ultra | samsung | samsung | SM-S948B | m3q | `adreno_840` | High |
| `oneplus_15` | OnePlus 15 (CPH2747) | OnePlus 15 | OnePlus | OnePlus | CPH2747 | OP60FFL1 | `adreno_840` | High |
| `xiaomi_17` | Xiaomi 17 (25113PN0EG) | Xiaomi 17 | Xiaomi | Xiaomi | 25113PN0EG | pudding | `adreno_840` | High |
| `samsung_s23_ultra` | Samsung Galaxy S23 Ultra (SM-S918B) | Galaxy S23 Ultra | samsung | samsung | SM-S918B | dm3q | `adreno_740` | Medium |
| `oneplus_11` | OnePlus 11 (CPH2449) | OnePlus 11 | OnePlus | OnePlus | CPH2449 | OP594DL1 | `adreno_740` | Medium |
| `xiaomi_13` | Xiaomi 13 (2211133G) | Xiaomi 13 | Xiaomi | Xiaomi | 2211133G | fuxi | `adreno_740` | Medium |
| `samsung_tab_s9_ultra` | Samsung Galaxy Tab S9 Ultra (SM-X910) | Galaxy Tab S9 Ultra | samsung | samsung | SM-X910 | gts9uwifi | `adreno_740` | Medium |
| `samsung_a36_5g` | Samsung Galaxy A36 5G (SM-A366B) | Galaxy A36 5G | samsung | samsung | SM-A366B | a36xq | `adreno_710` | Low |

The seven kept devices keep every string and every recommended tier they have today. Only their
`gpu_tier` value is renamed (Ultra to High, High to Medium). The new device's recommended tiers are
`4 GB / 64 GB` (4 vCPU, 4096 MB, 64 GB), `6 GB / 128 GB` (4, 6144, 128) and `8 GB / 128 GB`
(6, 8192, 128), and its specification line is
`Real hardware: 6-12 GB RAM / 128-256 GB · Snapdragon 6 Gen 3 · Adreno 710`.

Removed: `qivplayer`, `samsung_s10`, `pixel_4`, `oneplus_7t`, `samsung_s8`, `pixel_2`,
`oneplus_5t`, and the GPU presets `default`, `adreno_540`, `adreno_640`.

### Constants

| Name | Value |
|---|---|
| `kDefaultModelPresetId` | `samsung_s23_ultra` |
| `kDefaultGpuPresetId` | `adreno_740` |
| `kCustomPresetId` | `custom` |
| `kBaselineModelPresetId` | `qivplayer` |
| `kBaselineGpuPresetId` | `default` |

### Migration map (D21)

| Stored GPU id | Becomes |
|---|---|
| `adreno_710`, `adreno_740`, `adreno_840`, `custom` | unchanged |
| `adreno_830` | `adreno_840` |
| `adreno_540`, `adreno_530` | `adreno_710` |
| anything else, including `default`, empty, `adreno_640`, `adreno_650`, `adreno_618`, `adreno_750`, the retired non-Adreno ids and unknown ids | `adreno_740` |

| Stored device id | Becomes |
|---|---|
| the eight catalog ids, `custom` | unchanged |
| `samsung_s25_ultra` | `samsung_s26_ultra` |
| `oneplus_13` | `oneplus_15` |
| `xiaomi_14_ultra` | `xiaomi_17` |
| `oneplus_12`, `oneplus_7t` | `oneplus_11` |
| `samsung_s8`, `pixel_2`, `oneplus_5t` | `samsung_a36_5g` |
| anything else, including `qivplayer`, empty, `samsung_s10`, `pixel_4`, `pixel_9_pro_xl`, `pixel_8a`, `samsung_a55`, `samsung_s24_ultra`, `asus_rog_8_pro`, `redmagic_9_pro`, `sony_xperia_1_vi` and unknown ids | `samsung_s23_ultra` |

### Identity rules

1. The preset id goes through the migration map.
2. A catalog id always carries the catalog's strings.
3. A Custom identity keeps its strings when each of them can go on the kernel command line
   (`encode_boot_prop_value`: brand, manufacturer, device code and GPU vendor up to 32 characters,
   model and GPU renderer up to 48). Otherwise the identity becomes the default identity.
4. `InstanceManager::create_instance` and the fresh path of `ensure_default_instance` set the
   default identity. `load_instance` returns a normalised identity and writes nothing. The UI save
   path normalises before it saves.
5. `InstanceConfig{}` keeps the baseline values. Only code that builds a configuration by hand, or
   calls `apply_baseline_identity`, boots the baseline.

### Guest table (D22)

| Renderer | Vulkan device id | Driver version | GL version string | Row |
|---|---|---|---|---|
| `Adreno (TM) 530` | `0x05030002` | `0x00500300` | `OpenGL ES 3.0 V@0615.0 QivPlayer` | new |
| `Adreno (TM) 540` | `0x05040001` | `0x00500400` | `OpenGL ES 3.0 V@0615.0 QivPlayer` | unchanged |
| `Adreno (TM) 640` | `0x06040001` | `0x00600400` | `OpenGL ES 3.0 V@0676.0 QivPlayer` | unchanged |
| `Adreno (TM) 710` | `0x07010000` | `0x00700100` | `OpenGL ES 3.0 V@0744.0 QivPlayer` | new |
| `Adreno (TM) 740` | `0x07040001` | `0x00700400` | `OpenGL ES 3.0 V@0744.0 QivPlayer` | unchanged |
| `Adreno (TM) 840` | `0x08040001` | `0x00800400` | `OpenGL ES 3.0 V@0805.0 QivPlayer` | unchanged |

### Hardware GPU matrix `[phase6h][gpu][hw]`, in row order

| Label | Kind | Vendor / renderer | ADB port | Marker | Expected Vulkan vendor / device id |
|---|---|---|---|---|---|
| `baseline` | engineering baseline, `apply_baseline_identity` | none | 15601 | `QIV6H_GDEF` | not checked (0 / 0) |
| `custom_adreno_530` | Custom GPU and Custom device: the Pixel XL recipe | Qualcomm / Adreno (TM) 530 | 15610 | `QIV6H_G530` | `0x5143` / `0x05030002` |
| `custom_adreno_540` | Custom GPU | Qualcomm / Adreno (TM) 540 | 15602 | `QIV6H_G540` | `0x5143` / `0x05040001` |
| `custom_adreno_640` | Custom GPU | Qualcomm / Adreno (TM) 640 | 15603 | `QIV6H_G640` | `0x5143` / `0x06040001` |
| `adreno_710` | catalog | Qualcomm / Adreno (TM) 710 | 15609 | `QIV6H_G710` | `0x5143` / `0x07010000` |
| `adreno_740` | catalog | Qualcomm / Adreno (TM) 740 | 15604 | `QIV6H_G740` | `0x5143` / `0x07040001` |
| `adreno_840` | catalog | Qualcomm / Adreno (TM) 840 | 15605 | `QIV6H_G840` | `0x5143` / `0x08040001` |

Ports 15609 and 15610 must be unused: `git grep -n -E '15609u|15610u' -- host/tests` is empty
before the change. If one is taken, use the next free port above 15610 and record it.

### Hardware GPU matrix in `host/tests/test_phase6f_hw.cpp`, in row order

| Label | Kind | Vendor / renderer | ADB port | Marker |
|---|---|---|---|---|
| `custom_adreno_540` | Custom GPU | Qualcomm / Adreno (TM) 540 | 15591 | `QIV6F_G540` |
| `custom_adreno_640` | Custom GPU | Qualcomm / Adreno (TM) 640 | 15592 | `QIV6F_G640` |
| `adreno_710` | catalog | Qualcomm / Adreno (TM) 710 | the first free port in 15595 to 15599 | `QIV6F_G710` |
| `adreno_740` | catalog | Qualcomm / Adreno (TM) 740 | 15593 | `QIV6F_G740` |
| `adreno_840` | catalog | Qualcomm / Adreno (TM) 840 | 15594 | `QIV6F_G840` |

## Changed expectations

A fresh instance used to be neutral, and the catalog used to have five GPUs and fourteen devices.
Existing tests say so. An existing assertion may change only under one of these rules:

- **Rule A, the subject is the catalog or the default:** the assertion states the old catalog
  content, the old migration result, or the identity of a fresh instance. Change the expected value
  to the one this plan defines. Example: `created->model_preset_id == "qivplayer"` becomes
  `== "samsung_s23_ultra"`.
- **Rule B, the test needs the baseline for another reason:** the test checks something about the
  image's own names or a neutral configuration, and creates its instance through
  `create_instance`. Keep the assertion. Add `qiv::app::apply_baseline_identity(cfg);` right after
  the instance is created, with a one-line comment that says why. Example: the Phase 6A check that
  the image's own model name is "QivPlayer" and never contains "x86_64".
- **Rule C, anything else:** stop and report. A threshold, a timeout, a count, a skip or a removed
  row is never rule A or B.

Every change goes into the "Changed expectations" table of `PROGRESS.md` and of the pull request:
file and line, test, old expectation, new expectation, rule.

Known places, from a search at the base commit. The inventory in story 6I.1 is the full list.

| File | What it says today | Rule |
|---|---|---|
| `host/tests/test_phase6f_unit.cpp`, catalog test case | 5 GPUs, `default` first, 4 tiers, 14 devices, the old migration results, a 12-row phone table, a draft with `adreno_640` | A |
| `host/tests/test_phase6f_unit.cpp`, "Phase 6H GPU" test case | four renderers in the guest table | A (six) |
| `host/tests/test_instance_manager.cpp` | `created->model_preset_id == "qivplayer"`, `created->gpu_preset_id == "default"`, a preset table loop | A |
| `host/tests/test_fluent_shell.cpp` | a draft with `adreno_640` and its strings | A (`adreno_710`) |
| `host/tests/test_phase6f_hw.cpp` | four matrix rows resolved through the catalog | the matrix table above |
| `host/tests/test_phase6h_hw.cpp` | five matrix rows resolved through the catalog | the matrix table above |
| `host/tests/test_phase6a_consumer_android.cpp` | `ro.product.model` is `QivPlayer` | B, if the instance comes from `create_instance` or from a loaded file |
| `host/tests/test_android_hal_logic.cpp` | includes the guest table header | check whether it lists the rows |

## Commands

Windows PowerShell 5.1, from the repository root. If a command does not match a script's real
parameters, the script wins: fix this section in the same commit.

```powershell
# Host build with warnings as errors, then the hardware-independent tests
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[hw]"

# This phase's unit tests, and the older ones it touches
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6i]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][catalog],[phase6h][gpu]~[hw],[shell]"

# The [hw] inventory must stay at 90
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hw]" --list-tests

# clang-tidy and the ASan compile check (7A.5 decision D15: the hosted
# `Windows x64 ASan & Clang-Tidy` job must be `success` on the exact commit)
.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
.\tools\build.ps1 -Preset clang-cl-asan -Target qiv_host_tests

# Hosted checks for the head commit
gh run list --branch feat/phase-6i-gpu-catalog-v2 --limit 5
gh pr checks <number>
```

WSL2 Ubuntu, from the repository root:

```bash
bash tools/ci_linux_check.sh
```

The hardware gate is the single PowerShell block in
`docs/plans/2026-12-12-phase-7a5-hardening.md` that sets every `QIV_REQUIRE_*` switch and runs the
43 non-soak filters (7A.5 decision D16), with one line in front of it:

```powershell
$env:QIV_AOSP_STAGE_DIR = (Resolve-Path '..\qiv-deps\stage\aosp16-6i').Path
```

The candidate image commands are in story 6I.7.

## Phase gate

Answer each with yes or no and the evidence, in the pull request description:

1. `git diff --stat origin/main...HEAD` lists only: `host/app/device_presets.*`,
   `host/app/instance_manager.*`, `host/app/main.cpp`, `host/shell/imgui_overlay.*`,
   `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp`, `host/tests/*`, `README.md`, `docs/*`,
   `.agents/*`.
2. Every hosted check is `success` on the head commit, none skipped, including
   `Windows x64 ASan & Clang-Tidy`.
3. `~[hw]` passed with 0 failed and 0 skipped. State the case count.
4. `"[hw]" --list-tests` is 90.
5. The story 6I.8 RED run failed inside the `custom_adreno_530` row on the live image.
6. All 43 non-soak filters passed on one commit against the candidate image, with no skip outside
   the D16 allow-list. Every commit after it touches only `docs/`, `README.md` and `.agents/`.
7. The live stage directory has the same hashes before and after the phase.
8. The owner wrote "UI accepted".
9. Every row of "Changed expectations" is rule A or rule B.
10. No commit and no pull request text says `Closes #11`.

## Evidence format

`<story id> | <commit> | <command> | <result> | <where the log is>`

## After the merge (owner steps)

The agent runs these only on the owner's explicit go, with every QivPlayer window closed.

1. Check again that the four hashes of `..\qiv-deps\stage\pre-w1-cb568c0` equal the recorded ones.
   That directory is the way back.
2. Copy the candidate over the live stage, without the userdata template:
   `robocopy ..\qiv-deps\stage\aosp16-6i ..\qiv-deps\stage\aosp16 /E /COPY:DAT /R:1 /W:1 /XF userdata.ext4.img`
   (an exit code below 8 is success). Hash every file of the live stage and compare with the
   candidate record in `PROGRESS.md`.
3. Take the new backup for 7A.5 W1: `system.erofs.img`, `vendor.erofs.img`,
   `android-ramdisk.cpio.gz` and `build\guest\bzImage` into
   `..\qiv-deps\stage\pre-w1-6i-<short merge commit>`, with their hashes.
4. 7A.5 W1 records those hashes as its baseline in its own preflight.
5. Keep `..\qiv-deps\stage\aosp16-6i` until 7A.5 W1 has passed its first hardware gate.

Way back: with QivPlayer closed, copy the three image files from
`..\qiv-deps\stage\pre-w1-cb568c0` over the live stage, and revert the merge commit.

## Phase exit

Phase 6I is done when the pull request is merged, the image is promoted, the new backup exists, and
`README.md` shows the phase as completed (a one-line documentation change after the promotion).
