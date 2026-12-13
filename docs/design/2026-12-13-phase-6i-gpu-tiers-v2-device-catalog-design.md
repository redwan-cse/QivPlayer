<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 6I: GPU tiers v2 and device catalog: Design

Status: approved by the owner on 2026-12-13 (decisions D17, D18, D23). The remaining choices are the
plan's defaults (D19 to D22, D24 to D26) in `docs/plans/phase-6i/DECISIONS.md`.

Written against `main` at `3efa9d1b95f88e55190a8eab88d606d1c1761193`.

## Goal

After this phase:

1. The GPU list has exactly three tiers and a Custom entry:
   Low: Adreno (TM) 710, Medium (Default): Adreno (TM) 740, High: Adreno (TM) 840, Custom.
2. The Device list has eight devices in three groups and a Custom entry. It has no
   "QivPlayer (Default)" and no "Base Model" group.
3. A new instance is a Samsung Galaxy S23 Ultra with Adreno (TM) 740.
4. An existing instance that used a retired or neutral identity opens with a current one, with its
   userdata, name and device name untouched.
5. The Android image knows the Adreno 710 and the Adreno 530 by Vulkan device id and GL version
   string, not only by name.
6. Every hardware gate passes on one commit with the rebuilt image.

## Not in this phase

- No Android 10 image and no per-Android-version catalog (D19). The code keeps one catalog.
- No change to what the renderer can do. OpenGL ES stays at 3.0 in the image, Vulkan stays opt-in
  (7A.5 D2), feature flags stay as they are (7A.5 S3.2). The GPU name changes what apps are told,
  not how fast they run.
- No change to the Play flow, the build fingerprint, signing, or certification.
- No change to the Vulkan `driverID` logic (7A.5 D6, S2.8).
- No rename of the first-run instance, whose display name is "QivPlayer (Default)". That is an
  instance name the user can edit, not a device model.
- No new hardware test case. The two GPU matrices get more rows inside the test cases that exist,
  so the D16 inventory stays at 90 `[hw]` tests.

## What exists today

All of this was read at the commit above.

| Area | File | State |
|---|---|---|
| Catalog | `host/app/device_presets.cpp` | 14 devices (1 neutral, 3 with Adreno 840, 4 with 740, 3 with 640, 3 with 540) and 5 GPUs (`default`, `adreno_540`, `adreno_640`, `adreno_740`, `adreno_840`) |
| Tiers | `host/app/device_presets.hpp` | `GpuPresetTier { Default, Low, Medium, High, Ultra }`, `GpuModelPreset::is_primary_tier` |
| Migration | `migrate_legacy_gpu_preset_id`, `migrate_legacy_model_preset_id` | Unknown GPU ids, and `custom`, become `default`. Unknown device ids become `qivplayer` |
| New instance | `InstanceManager::create_instance`, `ensure_default_instance` | Start from `InstanceConfig{}`: `model_preset_id = "qivplayer"`, `gpu_preset_id = "default"`, empty GPU strings |
| Load | `deserialize_instance_json` in `host/app/instance_manager.cpp` | Runs both migration functions. Copies the catalog strings only when the id changed |
| Launch | `build_android_launch_plan` | Adds `androidboot.qiv_brand`, `qiv_manufacturer`, `qiv_model`, `qiv_device` only when they differ from the neutral values, and `androidboot.qiv_gpu_vendor`, `qiv_gpu_renderer` only when `gpu_preset_id != "default"` |
| Device UI | `host/shell/imgui_overlay.cpp`, Model tab | Groups "Base Model", "Ultra Tier (Adreno 840)", "High Tier (Adreno 740)", "Medium Tier (Adreno 640)", "Low Tier (Adreno 540)", then "Custom" with an edit dialog |
| GPU UI | same file | "Automatic (Recommended)" with the neutral entry, then "4 Canonical Virtual GPU Tiers". No Custom entry |
| Guest table | `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp` | Rows for Adreno 540, 640, 740, 840. A renderer without a row is reported by name, with the image's own Vulkan device id and GL version string |
| Hardware matrix | `host/tests/test_phase6h_hw.cpp`, `[phase6h][gpu][hw]` | Five rows (`default`, 540, 640, 740, 840), each resolved through the catalog |
| Hardware matrix | `host/tests/test_phase6f_hw.cpp` | Four rows (540, 640, 740, 840), each resolved through the catalog |

Two facts shape the design:

- The hardware tests call `InstanceManager::create_instance` and boot the configuration it returns,
  without reloading it. Whatever a new instance is, the gates boot.
- All ten test files that boot the Android image read the stage directory from
  `QIV_AOSP_STAGE_DIR` first. A rebuilt image can be tested next to the live one.

## Design

### 1. One catalog module with the rules in it

`host/app/device_presets.{hpp,cpp}` holds the data and every rule about it, as pure functions with
no Windows dependency:

- three GPU presets and eight device presets;
- `kDefaultModelPresetId`, `kDefaultGpuPresetId`, `kCustomPresetId`, and the two baseline ids;
- the migration map (D21);
- `DeviceIdentity` and `GpuIdentity` value types, `normalize_device_identity` and
  `normalize_gpu_identity`, and the two validators for Custom identities.

The normalising functions have one postcondition each: the preset id is a catalog id or `custom`;
a catalog id carries the catalog's strings; a Custom identity carries strings that can go on the
kernel command line. Everything else in the phase calls these functions and adds no rule of its own.

The complete files are in `docs/plans/phase-6i/snippets/`. They were compiled and their rules were
exercised outside the repository (see the snippets README).

### 2. Three places apply the rules

| Place | Function | Effect |
|---|---|---|
| A new instance | `apply_default_identity(cfg)` in `create_instance` and in the fresh path of `ensure_default_instance` | Galaxy S23 Ultra and Adreno (TM) 740 |
| Load | `normalize_instance_identity(cfg)` in `deserialize_instance_json` | Retired, unknown, empty and neutral ids move to the catalog. Nothing is written to disk |
| Save from the UI | `normalize_instance_identity(*loaded)` before `save_instance` in `host/app/main.cpp` | The UI cannot store a neutral or broken identity |

`InstanceConfig{}` keeps its neutral member defaults. `build_android_launch_plan` is not changed:
with the neutral values it adds no identity arguments, which is the engineering baseline that the
direct-boot path, the launch-plan unit tests and the baseline row of the GPU matrix use.
`apply_baseline_identity(cfg)` gives a test that baseline after `create_instance`.

### 3. UI

- Device list: "High Tier (Adreno 840)", "Medium Tier (Adreno 740)", "Low Tier (Adreno 710)",
  then "Custom". The edit dialog is unchanged.
- GPU list: the three tiers under "GPU Tier", then "Custom...", which opens a dialog with Vendor
  (up to 32 characters) and Renderer (up to 48). Apply validates and keeps the dialog open on an
  invalid value. The line under the list always shows the reported vendor and renderer.
- Choosing a device still never changes RAM, storage, CPU or GPU. The "Apply Recommended GPU"
  chip stays.
- The settings draft is filled through the normalising functions, so it can never hold a neutral
  id.

### 4. Guest table

Two rows are added (D22). The lookup is by case-insensitive substring of the renderer, so the rows
only need distinct names, which they have. The ICD and the GL library read the table already and
need no change.

Because a guest source changes, the staged image no longer matches the source after story 6I.4.
The image is rebuilt once, into a candidate directory (D25).

### 5. Tests

- Unit tests for the catalog, the migration map, the identity rules, new instances, load, the
  Custom GPU helpers and the guest table. They run in hosted CI.
- Existing unit tests that encode the old catalog or the old default are updated, each listed in
  the pull request.
- The two hardware GPU matrices carry their strings in the rows. Catalog rows also assert that the
  catalog agrees. Custom rows go through the Custom path. One row is the engineering baseline.
  One row is the Pixel XL recipe.
- Hardware tests that asserted a neutral value for a fresh instance are handled by one written
  rule (plan, "Changed expectations").
- The full D16 gate (43 non-soak filters) runs on one commit against the candidate image.

### 6. Rollout and rollback

- Code: one pull request. Reverting it restores the old catalog. An `instance.json` saved after
  the change still loads on the old code: its ids are either still known there
  (`adreno_740`, `adreno_840`, the seven kept devices) or fall back the old way (`adreno_710` and
  `samsung_a36_5g` become `default` and `qivplayer`, `custom` GPU becomes `default`).
- Image: the live stage directory is untouched until promotion. The backup taken before 7A.5 W1,
  `..\qiv-deps\stage\pre-w1-cb568c0`, holds the image from before this phase and is the rollback
  source. Its hashes are checked in story 6I.1.

## Alternatives that were rejected

| Alternative | Why not |
|---|---|
| Keep the neutral entries and only relabel them | The owner asked for their removal. Two entries that mean "no identity" in a three-tier list invite the question this phase is meant to end |
| Change the `InstanceConfig{}` member defaults to the Galaxy S23 Ultra | Every test and the direct-boot path that build a configuration by hand would silently change identity, and nothing would be left to prove that the image boots with no identity arguments |
| Leave `create_instance` neutral and set the default identity only in the UI and CLI | Tests and product would create instances in two different ways, and the hardware gates would keep testing an identity no user gets |
| Keep retired identities as Custom, with their old strings | Instances would keep showing tiers that no longer exist. The two earlier catalog changes mapped retired ids onto the catalog, and users have seen that behaviour |
| Add the Pixel XL to the catalog now | It is an Android 10 phone. On the Android 16 image it cannot be a verified preset. It becomes one with the Android 10 image (D19) |
| Skip the guest rows and let the names pass through | The Low tier would report the image's own Vulkan device id and GL version string, unlike the other two tiers |
| Rebuild the image into the live stage directory | A failed build or gate would leave the owner's instances on an untested image |
| Do this inside 7A.5 wave W3 | The owner wants it before W1, and W1 should start from the identity and the image it will be tested with |

## Risks

| Risk | Handling |
|---|---|
| An existing instance reports a different phone after the upgrade, and an app or account treats it as a new device | Intended by D17 and D21, and stated in the README. Userdata is not touched. The identity changes at the next boot, like any identity edit |
| A hardware test fails only because a fresh instance is no longer neutral | The written rule in the plan. Every such edit is listed with file, line, old and new expectation |
| A game reads the Adreno name and enables an option the renderer cannot do | No new capability is claimed. The same names were selectable before and passed the GPU matrix. The matrix runs again for every row |
| The published device id for a new row is wrong | D22 names the sources. The ids only have to be distinct and stable for the gates. A correction is one line and one rebuild |
| The image build fails or takes hours | It runs once, unattended, into the candidate directory. The live image stays usable |
| Legal exposure of naming real devices by default | The owner's decision (D17). Issue #11 stays open, and 7A.5 story S3.6 still produces the owner's record and the notice text |

## Relation to Phase 7A.5

- 7A.5 D9 said "neutral identity by default". D17 supersedes that half. The other half, the Play
  flow being opt-in, stands.
- 7A.5 S3.6 (issue #11) keeps the parts D17 does not answer: the owner's record, the notice text,
  and the Play flow. A note at the top of S3.6 says so.
- 7A.5 S2.8 and D6 say that a hardware vendor's values appear only under an identity the user
  chose. After D17 that reads "under the instance's identity". This phase does not touch the
  `driverID` logic. A note at the top of S2.8 says so.
- 7A.5 W1 takes its baseline after this phase is merged and the image is promoted.
