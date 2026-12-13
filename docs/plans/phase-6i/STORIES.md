<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 6I stories

Read the plan first: `docs/plans/2026-12-13-phase-6i-gpu-tiers-v2-device-catalog.md`. Its "Binding
data" section holds every value these stories use. The stories run in this order and no other.

Line numbers are those of `main` at `3efa9d1b95f88e55190a8eab88d606d1c1761193`. If a line moved,
find the code by the quoted text.

Code blocks marked "compiled" were built and checked outside the repository (see
`snippets/README.md`). Every other code block was never compiled: the intent is binding, the code
is yours to get right.

---

## 6I.1 Preflight and baseline

**Changes:** `docs/plans/phase-6i/PROGRESS.md` only.

**Why:** the phase starts from a known commit, a known image and a list of every place that names
the old catalog.

**Do:**

- [ ] `git status --porcelain` is empty, `git fetch origin`, `git rev-parse origin/main`.
      `gh pr view 27 --json state,mergedAt,mergeCommit` says `MERGED`. If not: stop.
- [ ] Look for earlier work that is not on `origin`: `git stash list`, `git branch -vv`,
      `git log --branches --not --remotes --oneline`. If you find Play Store, Play Protect or GMS
      changes you made earlier, do not carry them into this phase. Put them on their own branch,
      push it, open a draft pull request named "WIP: Play changes for review", and go back to the
      phase branch. Record what you found and where it went. Do not merge it and do not rebase the
      phase on it.
- [ ] Check the anchored files. Each command prints a blob hash. Expected values:

      | Command | Expected |
      |---|---|
      | `git rev-parse origin/main:host/app/device_presets.hpp` | `72f9f65fc418ace39b638256b310cc9bc8d1f057` |
      | `git rev-parse origin/main:host/app/device_presets.cpp` | `54a73e041e5f45c08be9a0dac034a15a65f26693` |
      | `git rev-parse origin/main:host/app/instance_manager.hpp` | `1680b63afa44f5a7a79e6f8c76f427ee734d6597` |
      | `git rev-parse origin/main:host/app/instance_manager.cpp` | `51ca132c36d24097c8e55f0359225def1e96f69a` |
      | `git rev-parse origin/main:host/shell/imgui_overlay.hpp` | `a94446cb5dfa2d179ea1a9de03e916f09a297a77` |
      | `git rev-parse origin/main:host/shell/imgui_overlay.cpp` | `8270afaa56377abd743d33adca3bc0ece6bdcc73` |
      | `git rev-parse origin/main:host/app/main.cpp` | `66b57710e445973c80b7a906122c569551f6bdfa` |
      | `git rev-parse origin/main:guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp` | `fb72d65f999e7ee2910339031e59366b95734315` |
      | `git rev-parse origin/main:host/tests/test_phase6f_unit.cpp` | `d574077d7639823bb0bacffaf50cd75f75871c6c` |
      | `git rev-parse origin/main:host/tests/test_phase6h_hw.cpp` | `e49c551ae2636e1bb8412b903ddb01cb352aa3f3` |
      | `git rev-parse origin/main:tools/build_aosp16.sh` | `177f53aa1b0166a7a14bfe949c9289cd37d9ff59` |

      A different hash means the file changed after this plan was written. Read the change and
      re-check every anchor in that file before you use it. Record which hashes differed.
- [ ] Run the reference inventory and keep the output. It is the work list for 6I.2 and 6I.5.

      ```powershell
      git grep -n -E 'GpuPresetTier::(Default|Ultra)|is_primary_tier' -- host guest
      git grep -n -E 'adreno_(540|640)|samsung_s8|pixel_2|oneplus_5t|samsung_s10|pixel_4|oneplus_7t' -- host guest tools
      git grep -n -E 'model_preset_id|gpu_preset_id|create_instance\(|ensure_default_instance\(' -- host
      git grep -n -E 'ro\.product\.(model|brand|manufacturer|device)|ro\.vendor\.qiv_gpu|Adreno \(TM\)' -- host/tests
      git grep -n -F 'QivPlayer (Default)' -- host docs README.md
      git grep -n -F 'Default (Native QivPlayer)' -- host docs README.md
      ```

- [ ] Baseline on the base commit: the host build with warnings as errors, `~[hw]`, clang-tidy,
      `tools/ci_linux_check.sh`, and `"[hw]" --list-tests` (expected 90). Commands are in the plan.
- [ ] Hash the backup, the live stage and the kernel. Read only.

      ```powershell
      Get-ChildItem '..\qiv-deps\stage\pre-w1-cb568c0' -File -Recurse | Get-FileHash -Algorithm SHA256
      Get-ChildItem '..\qiv-deps\stage\aosp16' -File -Recurse | Get-FileHash -Algorithm SHA256
      Get-FileHash -Algorithm SHA256 '.\build\guest\bzImage'
      ```

      Expected in the backup:

      | File | SHA-256 |
      |---|---|
      | `system.erofs.img` | `7e8da7bb70ac1ba44b5cce9088aa371ec0c4534c36f6bff2c148fbf35ed1a521` |
      | `vendor.erofs.img` | `0a5e3c8bc3518763c97c1f374f112cdd1781e78a08ed4cf934a1bac7b50a11ae` |
      | `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
      | `bzImage` | `bfa500b686ce3e5b70e25eca7814e0c33f67bc1a91963dd3aff6c9166dc033c2` |

      Record whether the live stage and `build\guest\bzImage` equal the backup. If they differ, say
      so plainly: the image was rebuilt since the backup, and the owner has to say which one is the
      baseline.

**Already verified, do not rerun:** the 43-filter hardware run on `f6c436b` (42 of 43) and the
Phase 4 boot-time series A and B recorded by pull request #27. Product sources have not changed
since. This phase runs the full hardware gate once, in 6I.8.

**Done when:** the Baseline table in `PROGRESS.md` is complete, with "not run" and a reason wherever
something did not run.

---

## 6I.2 Catalog v2, migration and identity rules

**Files:**
- Replace: `host/app/device_presets.hpp`, `host/app/device_presets.cpp`
- Modify: `host/app/instance_manager.hpp`, `host/app/instance_manager.cpp`,
  `host/shell/imgui_overlay.cpp`, `host/app/main.cpp`
- Create: `host/tests/test_phase6i_unit.cpp`, and register it in `host/tests/CMakeLists.txt`
- Modify, rule A only: `host/tests/test_phase6f_unit.cpp`, `host/tests/test_instance_manager.cpp`,
  `host/tests/test_fluent_shell.cpp`, and any other unit test the inventory names

**Why:** today the catalog, the "unknown id" fallbacks, new instances and the settings draft all
name the neutral identity. After this story one module owns the data and the rules, and three
places apply them (design, sections 1 and 2). It is one commit because the catalog, the load path
and the default cannot disagree for even one commit without breaking round-trip tests.

**Tests first:**

- [ ] Create `host/tests/test_phase6i_unit.cpp` from `snippets/test_phase6i_unit.cpp.fragment`,
      without the `[phase6i][custom_gpu]` and `[phase6i][guest_table]` cases (they belong to 6I.3
      and 6I.4).
- [ ] To get a failure on an assertion and not on a missing symbol: add the new declarations to
      both headers first, with these temporary bodies, and change no data yet.
      `default_device_model_preset()` and `default_gpu_model_preset()` return the first catalog
      entry. `default_device_identity()` and `default_gpu_identity()` return `{}`. Both validators
      return `true`. Both `normalize_*` functions return their argument. `apply_default_identity`,
      `apply_baseline_identity` and `normalize_instance_identity` do nothing.
- [ ] Build and run `"[phase6i]"`. Expected: every case fails. Paste the first failing line of each
      case into `PROGRESS.md`. Examples of what to expect: `gpus.size() == 3u` with 5,
      `migrate_legacy_gpu_preset_id(from) == to` with `default`, and
      `created->model_preset_id == "samsung_s23_ultra"` with `qivplayer`.

**Do:**

- [ ] Replace `host/app/device_presets.hpp` and `.cpp` with
      `snippets/device_presets.hpp.fragment` and `snippets/device_presets.cpp.fragment`. These two
      files are the binding data of the plan in code. Do not edit a value.
- [ ] `host/app/instance_manager.hpp`: declare the three functions below, after
      `apply_hardware_defaults`.
- [ ] `host/app/instance_manager.cpp`:
  - define them;
  - in `deserialize_instance_json`, replace the two blocks that start with
    `if (const std::string_view migrated_model = ...` and
    `if (const std::string_view migrated_gpu = ...` (and their comment) with one call,
    `normalize_instance_identity(cfg);`;
  - in `InstanceManager::create_instance`, and in the fresh path of
    `InstanceManager::ensure_default_instance` (the part after the two early returns), call
    `apply_default_identity(cfg);` right after `cfg.net_mode = NetMode::Wifi;`.
  - Do not change `build_android_launch_plan`, `clone_instance`, `save_instance` or the
    `InstanceConfig` member defaults.
- [ ] `host/shell/imgui_overlay.cpp`:
  - `populate_draft_from_card_impl`, lines 101 to 108: fill the eight identity fields through the
    normalising functions (example below). The fallbacks to `"qivplayer"`, `"QivPlayer"` and
    `"default"` go.
  - Device list, lines 2050 to 2054: three groups, `High Tier (Adreno 840)`,
    `Medium Tier (Adreno 740)`, `Low Tier (Adreno 710)`. The `Base Model` group goes. The `Custom`
    entry and the edit dialog stay as they are.
  - "Apply Recommended GPU" chip, lines 2096 to 2097: the condition becomes `rec_gpu != nullptr`.
  - GPU list, lines 2123 to 2154: one heading `GPU Tier` with the three presets in catalog order.
    The preview for an id that is not in the catalog is `Custom`. The line under the list always
    reads `Reported: <vendor> / <renderer>`. The texts `Automatic (Recommended)`,
    `4 Canonical Virtual GPU Tiers`, `Default (Native QivPlayer)` and
    `Reported: Native QivPlayer ANGLE / Vulkan strings` go. The `Custom...` entry comes in 6I.3.
  - `apply_gpu_preset_to_draft`, lines 2959 to 2972: goes through `normalize_gpu_identity`
    (example below). It can no longer produce `"default"`.
  - `apply_device_model_preset_to_draft` is not changed.
- [ ] `host/app/main.cpp`, lines 3015 to 3026: after the eight identity fields are copied from
      `act.settings` into `loaded`, call `qiv::app::normalize_instance_identity(*loaded);` before
      `save_instance`. The fallback `gpu_preset_id.empty() ? "default"` goes. The fallback
      `model_preset_id.empty() ? "custom"` stays, written with `kCustomPresetId`.
- [ ] Update the existing unit tests under rule A. Known places:
  - `test_phase6f_unit.cpp`, the catalog test case: 3 GPUs and no `default` entry, the tier table,
    the removed GPU ids (now also `default`, `adreno_540`, `adreno_640`), every migration line
    (use the map in the plan), 8 devices, the phone table (the eight rows of the plan), and the
    draft that uses `adreno_640` (use `adreno_710` and its strings). The legacy `instance.json`
    block keeps its expectations: it already expects the Galaxy S23 Ultra and Adreno 740. Rename
    the test case so it no longer says "4-tier" and "14".
  - `test_instance_manager.cpp`: `created->model_preset_id` and `created->gpu_preset_id`, and the
    preset table loop.
  - `test_fluent_shell.cpp`: the draft that uses `adreno_640`.
  - A test that stores other strings under a catalog id and expects them back after a load is
    rule A too: under D21 a catalog id carries the catalog's strings. Such a test uses `custom`
    if it needs its own strings.
- [ ] List every changed expectation in `PROGRESS.md`.

**Example (not compiled): `host/app/instance_manager.hpp`**

```cpp
// Sets the identity every new instance starts with (Phase 6I, D17):
// Samsung Galaxy S23 Ultra with Adreno (TM) 740.
void apply_default_identity(InstanceConfig& cfg);

// Resets the identity to the engineering baseline, which is what InstanceConfig{} holds: the
// launch plan then adds no identity arguments and the image reports its own names. For tests and
// direct boots only. The UI cannot reach it and load_instance() never returns it.
void apply_baseline_identity(InstanceConfig& cfg);

// Makes the identity safe to store and to boot (Phase 6I, D21). See normalize_device_identity()
// and normalize_gpu_identity() in device_presets.hpp. Touches the eight identity fields only.
void normalize_instance_identity(InstanceConfig& cfg);
```

**Example (not compiled): `host/app/instance_manager.cpp`**

```cpp
namespace {

void set_device_identity(InstanceConfig& cfg, DeviceIdentity dev) {
    cfg.model_preset_id = std::move(dev.preset_id);
    cfg.device_brand = std::move(dev.brand);
    cfg.device_manufacturer = std::move(dev.manufacturer);
    cfg.device_model = std::move(dev.model);
    cfg.device_code = std::move(dev.device_code);
}

void set_gpu_identity(InstanceConfig& cfg, GpuIdentity gpu) {
    cfg.gpu_preset_id = std::move(gpu.preset_id);
    cfg.gpu_vendor = std::move(gpu.vendor);
    cfg.gpu_renderer = std::move(gpu.renderer);
}

} // namespace

void apply_default_identity(InstanceConfig& cfg) {
    set_device_identity(cfg, default_device_identity());
    set_gpu_identity(cfg, default_gpu_identity());
}

void apply_baseline_identity(InstanceConfig& cfg) {
    const InstanceConfig baseline{};
    set_device_identity(cfg, DeviceIdentity{baseline.model_preset_id, baseline.device_brand,
                                            baseline.device_manufacturer, baseline.device_model,
                                            baseline.device_code});
    set_gpu_identity(cfg, GpuIdentity{baseline.gpu_preset_id, baseline.gpu_vendor, baseline.gpu_renderer});
}

void normalize_instance_identity(InstanceConfig& cfg) {
    set_device_identity(cfg, normalize_device_identity(DeviceIdentity{
        cfg.model_preset_id, cfg.device_brand, cfg.device_manufacturer, cfg.device_model, cfg.device_code}));
    set_gpu_identity(cfg, normalize_gpu_identity(GpuIdentity{
        cfg.gpu_preset_id, cfg.gpu_vendor, cfg.gpu_renderer}));
}
```

**Example (not compiled): `host/shell/imgui_overlay.cpp`**

```cpp
// populate_draft_from_card_impl: replaces lines 101 to 108
    const qiv::app::DeviceIdentity dev = qiv::app::normalize_device_identity(qiv::app::DeviceIdentity{
        card.model_preset_id, card.device_brand, card.device_manufacturer, card.device_model, card.device_code});
    draft.model_preset_id = dev.preset_id;
    draft.device_brand = dev.brand;
    draft.device_manufacturer = dev.manufacturer;
    draft.device_model = dev.model;
    draft.device_code = dev.device_code;
    const qiv::app::GpuIdentity gpu = qiv::app::normalize_gpu_identity(
        qiv::app::GpuIdentity{card.gpu_preset_id, card.gpu_vendor, card.gpu_renderer});
    draft.gpu_preset_id = gpu.preset_id;
    draft.gpu_vendor = gpu.vendor;
    draft.gpu_renderer = gpu.renderer;

// Device list groups: replaces the five draw_model_group calls
                draw_model_group("High Tier (Adreno 840)", qiv::app::GpuPresetTier::High);
                draw_model_group("Medium Tier (Adreno 740)", qiv::app::GpuPresetTier::Medium);
                draw_model_group("Low Tier (Adreno 710)", qiv::app::GpuPresetTier::Low);

// GPU list: replaces the body of the "##ModelGpuCard" card after the two text lines
            const auto gpus = qiv::app::gpu_model_presets();
            const auto* cur_gpu = qiv::app::find_gpu_model_preset(d.gpu_preset_id);
            const char* gpu_preview = (cur_gpu != nullptr) ? cur_gpu->display_name : "Custom";
            ImGui::SetNextItemWidth(std::min(300.0f * sc, pane_w - 32.0f * sc));
            if (ImGui::BeginCombo("##GpuModelCombo", gpu_preview)) {
                ImGui::SeparatorText("GPU Tier");
                for (const auto& g : gpus) {
                    const bool sel = (d.gpu_preset_id == g.id);
                    if (ImGui::Selectable(g.display_name, sel)) {
                        apply_gpu_preset_to_draft(d, g.id);
                    }
                    if (sel) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::TextDisabled("Reported: %s / %s", d.gpu_vendor.c_str(), d.gpu_renderer.c_str());

// apply_gpu_preset_to_draft: replaces the whole body
void apply_gpu_preset_to_draft(HudSettingsDraft& draft, std::string_view gpu_preset_id) {
    // A catalog id brings the catalog's strings. "custom" keeps the draft's strings when they are
    // valid. Every other id moves through the migration map (Phase 6I, D21).
    qiv::app::GpuIdentity next = qiv::app::normalize_gpu_identity(
        qiv::app::GpuIdentity{std::string(gpu_preset_id), draft.gpu_vendor, draft.gpu_renderer});
    draft.gpu_preset_id = std::move(next.preset_id);
    draft.gpu_vendor = std::move(next.vendor);
    draft.gpu_renderer = std::move(next.renderer);
    draft.dirty = true;
}
```

**Example (not compiled): `host/app/main.cpp`, the settings save path**

```cpp
                        loaded->model_preset_id = act.settings.model_preset_id.empty()
                                                      ? std::string(qiv::app::kCustomPresetId)
                                                      : act.settings.model_preset_id;
                        loaded->device_brand = act.settings.device_brand;
                        loaded->device_manufacturer = act.settings.device_manufacturer;
                        loaded->device_model = act.settings.device_model;
                        loaded->device_code = act.settings.device_code;
                        loaded->gpu_preset_id = act.settings.gpu_preset_id;
                        loaded->gpu_vendor = act.settings.gpu_vendor;
                        loaded->gpu_renderer = act.settings.gpu_renderer;
                        // The UI can never store a neutral or broken identity (Phase 6I, D21).
                        qiv::app::normalize_instance_identity(*loaded);
```

**Verify:**

```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6i]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6g][catalog],[phase6h][gpu]~[hw],[shell]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hw]" --list-tests
.\tools\run_clang_tidy.ps1 -Preset clang-cl-relwithdebinfo
git grep -n -E 'GpuPresetTier::(Default|Ultra)|is_primary_tier' -- host guest
```

The last command prints nothing. `"[hw]" --list-tests` still says 90. The two hardware matrix files
compile but would fail on hardware until 6I.5: that is expected, and they are not run before 6I.8.

**Done when:**

- [ ] `"[phase6i]"` passes, `~[hw]` passes with 0 skipped, clang-tidy is clean.
- [ ] The Device list has three groups and Custom. The GPU list has three entries.
- [ ] `create_instance` and a first run produce the Galaxy S23 Ultra with Adreno (TM) 740.
- [ ] No test and no product path can get the baseline out of `load_instance` or out of the
      settings draft.
- [ ] `git diff --stat` for this commit lists only the files named above.

---

## 6I.3 Custom GPU

**Files:**
- Modify: `host/shell/imgui_overlay.hpp`, `host/shell/imgui_overlay.cpp`, `host/app/main.cpp`
- Test: `host/tests/test_phase6i_unit.cpp` (add the `[phase6i][custom_gpu]` case)

**Why:** the Device list has a Custom entry and the GPU list has none. The owner needs the Pixel XL
with Adreno (TM) 530 before the Android 10 image exists (D20). The rules for a Custom GPU are
already in the catalog module since 6I.2: this story adds the way in.

**Tests first:**

- [ ] Add the `[phase6i][custom_gpu]` case from the fragment. Declare
      `apply_custom_gpu_to_draft` in `imgui_overlay.hpp` with a temporary body that returns `true`
      and changes nothing.
- [ ] Run `"[phase6i][custom_gpu]"`. Expected: it fails on
      `draft.gpu_preset_id == "custom"`. Paste the line into `PROGRESS.md`.

**Do:**

- [ ] `imgui_overlay.hpp`: declare
      `[[nodiscard]] bool apply_custom_gpu_to_draft(HudSettingsDraft& draft, std::string_view vendor, std::string_view renderer);`
      next to `apply_gpu_preset_to_draft`. Add four private members to `ImGuiOverlay`, next to
      `open_custom_model_popup_` and the `edit_*_buf_` arrays: `bool open_custom_gpu_popup_ = false;`,
      `bool custom_gpu_error_ = false;`, `char edit_gpu_vendor_buf_[33]{};`,
      `char edit_gpu_renderer_buf_[49]{};`. The sizes are `kMaxBootIdentityShortLen + 1` and
      `kMaxBootIdentityLongLen + 1`, like the device buffers.
- [ ] `imgui_overlay.cpp`:
  - define `apply_custom_gpu_to_draft` (example below);
  - in the GPU list, after the three presets: a separator and a `Custom...` entry that is shown as
    selected when the draft's GPU id is not in the catalog. Choosing it copies the draft's current
    vendor and renderer into the two buffers, clears the error flag and sets
    `open_custom_gpu_popup_`;
  - the dialog, right after the device dialog that ends near line 2233, at the same nesting level,
    so that `OpenPopup` and `BeginPopupModal` share one ID stack (the device dialog shows the
    pattern). Apply calls `apply_custom_gpu_to_draft`. On `false` the dialog stays open and shows
    one error line. Cancel changes nothing.
- [ ] `host/app/main.cpp`, the validation block near lines 2951 to 2957: add one check before it.
      When `act.settings.gpu_preset_id == qiv::app::kCustomPresetId` and
      `!qiv::app::is_valid_custom_gpu_identity(act.settings.gpu_vendor, act.settings.gpu_renderer)`,
      show the existing toast text for GPU strings and `break`. The existing check stays.
- [ ] Do not add validation to the device dialog (follow-up 8). Do not add an edit button.

**Example (not compiled):**

```cpp
// host/shell/imgui_overlay.cpp
bool apply_custom_gpu_to_draft(HudSettingsDraft& draft, std::string_view vendor, std::string_view renderer) {
    if (!qiv::app::is_valid_custom_gpu_identity(vendor, renderer)) {
        return false;
    }
    draft.gpu_preset_id = std::string(qiv::app::kCustomPresetId);
    draft.gpu_vendor = std::string(vendor);
    draft.gpu_renderer = std::string(renderer);
    draft.dirty = true;
    return true;
}

// GPU list, after the loop over the presets and before ImGui::EndCombo()
                ImGui::Separator();
                if (ImGui::Selectable("Custom...", cur_gpu == nullptr)) {
                    copy_str_to_buf(edit_gpu_vendor_buf_, sizeof(edit_gpu_vendor_buf_), d.gpu_vendor);
                    copy_str_to_buf(edit_gpu_renderer_buf_, sizeof(edit_gpu_renderer_buf_), d.gpu_renderer);
                    custom_gpu_error_ = false;
                    open_custom_gpu_popup_ = true;
                }

// The dialog, after the "Edit Device Identity##QivCustomModelPopup" block
        if (open_custom_gpu_popup_) {
            ImGui::OpenPopup("Custom GPU Identity##QivCustomGpuPopup");
            open_custom_gpu_popup_ = false;
        }
        if (ImGui::BeginPopupModal("Custom GPU Identity##QivCustomGpuPopup", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Report a Custom GPU Name to Android Apps");
            ImGui::TextDisabled("Identity only: it changes the reported strings, not speed or features.");
            ImGui::TextDisabled("Allowed characters: A-Z, a-z, 0-9, spaces, '.', '_', '-', '+', '(', ')'");
            ImGui::Spacing();
            ImGui::SetNextItemWidth(260.0f * sc);
            ImGui::InputText("Vendor", edit_gpu_vendor_buf_, sizeof(edit_gpu_vendor_buf_));
            ImGui::SetNextItemWidth(260.0f * sc);
            ImGui::InputText("Renderer", edit_gpu_renderer_buf_, sizeof(edit_gpu_renderer_buf_));
            if (custom_gpu_error_) {
                ImGui::TextColored(ImVec4(0.84f, 0.18f, 0.18f, 1.0f),
                                   "Fill in both fields with the allowed characters (vendor up to 32, renderer up to 48).");
            }
            ImGui::Spacing();
            if (primary_accent_button("Apply", ImVec2(100.0f * sc, 28.0f * sc))) {
                if (apply_custom_gpu_to_draft(d, edit_gpu_vendor_buf_, edit_gpu_renderer_buf_)) {
                    custom_gpu_error_ = false;
                    ImGui::CloseCurrentPopup();
                } else {
                    custom_gpu_error_ = true;
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90.0f * sc, 28.0f * sc))) {
                custom_gpu_error_ = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
```

The red is the one the file already uses for its `Error: %s` line near line 2431.

**Verify:** the 6I.2 commands. `"[phase6i]"` now has one more passing case.

**Done when:**

- [ ] The GPU list ends with `Custom...`, and the dialog rejects an empty or invalid value without
      closing.
- [ ] A Custom GPU survives save and load, and reaches the kernel command line.
- [ ] The Pixel XL recipe of D20 gives exactly the command-line fragment the test expects.

---

## 6I.4 Guest table rows for Adreno 710 and 530

**Files:**
- Modify: `guest/android/hardware/qiv/gl/qiv_gpu_identity.hpp`
- Test: `host/tests/test_phase6i_unit.cpp` (add the `[phase6i][guest_table]` case),
  `host/tests/test_phase6f_unit.cpp` (the "Phase 6H GPU" case), and
  `host/tests/test_android_hal_logic.cpp` only if it lists the table's rows

**Why:** without a row, a renderer name passes through, but the Vulkan device id and the GL version
string stay the image's own. The Low tier and the Pixel XL recipe would then be the only identities
with half an identity (D22).

**Tests first:**

- [ ] Add the `[phase6i][guest_table]` case. Run it. Expected: it fails on `meta.has_value()` for
      `Adreno (TM) 530`. Paste the line into `PROGRESS.md`.

**Do:**

- [ ] Replace `lookup_adreno_tier_metadata` and its comment with
      `snippets/qiv_gpu_identity_table.fragment` (compiled). It adds two rows and changes no
      existing row.
- [ ] `test_phase6f_unit.cpp`, the "Phase 6H GPU" case: the renderer list gets
      `Adreno (TM) 530` and `Adreno (TM) 710` (rule A), and the test case name no longer says
      "4-tier".
- [ ] Change nothing else under `guest/`. The ICD and the GL library already read the table.

**Verify:** the 6I.2 commands, and in WSL2 `bash tools/ci_linux_check.sh`.

**Done when:**

- [ ] The six rows of the plan are in the table, with distinct device ids and driver versions.
- [ ] `PROGRESS.md` says, in the story row: "guest source changed, the staged image is stale until
      6I.7".

---

## 6I.5 Hardware matrices and changed expectations

**Files (tests only):** `host/tests/test_phase6h_hw.cpp`, `host/tests/test_phase6f_hw.cpp`, and the
hardware tests that the inventory and rule B name (`host/tests/test_phase6a_consumer_android.cpp`
is the known one).

**Why:** the two GPU matrices resolve every row through the catalog, and two of their rows left
the catalog. The neutral row was neutral only because a fresh instance was. And any hardware test
that expected a neutral fresh instance now gets a Galaxy S23 Ultra.

**Do:**

- [ ] `test_phase6h_hw.cpp`, test case `[phase6h][gpu][hw]`: replace `GpuMatrixCase`, the row
      array and the first lines of the loop as in the example. The seven rows are the plan's.
      Keep every check in the loop body. Replace `preset->vendor` and `preset->renderer` with
      `tc.vendor` and `tc.renderer`, and `tc.gpu_id` with `tc.label`. Add the four `ro.product.*`
      checks for the Pixel XL row. Rename the test case to
      `Phase 6H GPU Matrix Gate: baseline, Custom Adreno 530/540/640 and tiers Adreno 710/740/840 pass GLES, Vulkan, Skia, Gallery2, Chromium, QivTestApk, and idle invariants`.
      The tags stay `[phase6h][gpu][hw]`.
- [ ] `test_phase6f_hw.cpp`, the GPU matrix (four rows, ports 15591 to 15594): the same change with
      the five rows of the plan. Catalog rows assert that the catalog entry exists and carries the
      row's strings. Custom rows set `gpu_preset_id` to `custom` and assert
      `is_valid_custom_gpu_identity`. Keep every check in the loop body.
- [ ] Go through every hardware test that calls `create_instance`, `ensure_default_instance` or
      `load_instance` and then asserts an identity value or a GL or Vulkan name (use the 6I.1
      inventory). For each one decide rule A, B or C from the plan and apply it.
      `test_phase6a_consumer_android.cpp` asserts that `ro.product.model` is `QivPlayer`: if its
      configuration comes from the instance manager, that is rule B.
      A test that builds `InstanceConfig{}` by hand needs no change.
- [ ] If the D16 inventory in `docs/plans/2026-12-12-phase-7a5-hardening.md` quotes the old name of
      the renamed test case, update the quote in this commit.
- [ ] List every changed expectation in `PROGRESS.md`.

**Example (not compiled): `host/tests/test_phase6h_hw.cpp`**

```cpp
    struct GpuMatrixCase {
        const char* label;        // logs and file names
        const char* catalog_id;   // nullptr for the baseline and for Custom rows
        const char* vendor;       // "" for the baseline
        const char* renderer;     // "" for the baseline
        bool pixel_xl_recipe;     // Custom device identity of decision D20
        uint16_t adb_port;
        const char* marker;
        uint32_t expected_vk_vendor_id;
        uint32_t expected_vk_device_id;
    };
    const std::array<GpuMatrixCase, 7> targets = {{
        {"baseline",          nullptr,      "",         "",                false, 15601u, "QIV6H_GDEF", 0u,      0u},
        {"custom_adreno_530", nullptr,      "Qualcomm", "Adreno (TM) 530", true,  15610u, "QIV6H_G530", 0x5143u, 0x05030002u},
        {"custom_adreno_540", nullptr,      "Qualcomm", "Adreno (TM) 540", false, 15602u, "QIV6H_G540", 0x5143u, 0x05040001u},
        {"custom_adreno_640", nullptr,      "Qualcomm", "Adreno (TM) 640", false, 15603u, "QIV6H_G640", 0x5143u, 0x06040001u},
        {"adreno_710",        "adreno_710", "Qualcomm", "Adreno (TM) 710", false, 15609u, "QIV6H_G710", 0x5143u, 0x07010000u},
        {"adreno_740",        "adreno_740", "Qualcomm", "Adreno (TM) 740", false, 15604u, "QIV6H_G740", 0x5143u, 0x07040001u},
        {"adreno_840",        "adreno_840", "Qualcomm", "Adreno (TM) 840", false, 15605u, "QIV6H_G840", 0x5143u, 0x08040001u},
    }};

    for (const auto& tc : targets) {
        TempDir tmp("qiv_phase6h_gpu");
        qiv::app::InstanceManager mgr(tmp.path / "instances");
        auto inst_res = mgr.create_instance(
            std::string("Qiv6H_") + tc.label, stage_dir / "userdata.ext4.img", qiv::app::AndroidProfile::Desktop);
        REQUIRE(inst_res.has_value());
        qiv::app::InstanceConfig cfg = *inst_res;
        // A fresh instance carries the default identity (Phase 6I, D17 and D24).
        REQUIRE(cfg.model_preset_id == qiv::app::kDefaultModelPresetId);
        REQUIRE(cfg.gpu_preset_id == qiv::app::kDefaultGpuPresetId);
        cfg.ram_mb = 4096u;
        cfg.vcpu_count = 4u;
        cfg.width = 1280u;
        cfg.height = 720u;
        cfg.dpi = 240u;
        cfg.adb_port = tc.adb_port;

        const bool is_baseline = (tc.renderer[0] == '\0');
        if (is_baseline) {
            // The engineering baseline: no identity arguments at all.
            qiv::app::apply_baseline_identity(cfg);
        } else if (tc.catalog_id != nullptr) {
            const auto* preset = qiv::app::find_gpu_model_preset(tc.catalog_id);
            REQUIRE(preset != nullptr);
            REQUIRE(std::string_view(preset->vendor) == tc.vendor);
            REQUIRE(std::string_view(preset->renderer) == tc.renderer);
            cfg.gpu_preset_id = preset->id;
            cfg.gpu_vendor = preset->vendor;
            cfg.gpu_renderer = preset->renderer;
        } else {
            REQUIRE(qiv::app::is_valid_custom_gpu_identity(tc.vendor, tc.renderer));
            cfg.gpu_preset_id = std::string(qiv::app::kCustomPresetId);
            cfg.gpu_vendor = tc.vendor;
            cfg.gpu_renderer = tc.renderer;
        }
        if (tc.pixel_xl_recipe) {
            cfg.model_preset_id = std::string(qiv::app::kCustomPresetId);
            cfg.device_brand = "google";
            cfg.device_manufacturer = "Google";
            cfg.device_model = "Pixel XL";
            cfg.device_code = "marlin";
        }

        auto sess = boot_live_android(stage_dir, bzimage, adb_exe, cfg, mgr.userdata_path(cfg.id), tc.marker);
        REQUIRE(trim_str(sess->adb_shell(L"getenforce", 5000u).output) == "Enforcing");
        if (tc.pixel_xl_recipe) {
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.brand", 5000u).output) == "google");
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.manufacturer", 5000u).output) == "Google");
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.model", 5000u).output) == "Pixel XL");
            REQUIRE(trim_str(sess->adb_shell(L"getprop ro.product.device", 5000u).output) == "marlin");
        }
        // ... the existing checks 1 to 5 follow, unchanged except for the three renames above
    }
```

**Verify:**

```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -Target qiv_host_tests -WarningsAsErrors
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "~[hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hw]" --list-tests
git grep -n -E '15609u|15610u' -- host/tests
```

`"[hw]" --list-tests` says 90. Each new port appears once. No hardware test is run in this story.

**Done when:**

- [ ] Both matrices carry their strings in the rows, and no row was dropped.
- [ ] Every hardware test that depends on the identity of a fresh instance is listed under rule A
      or B.
- [ ] The build is clean and `~[hw]` passes.

---

## 6I.6 Documents and decision notes

**Files (documents only):** `README.md`, `docs/BETA_STATUS_AND_BACKLOG.md`,
`docs/GPU_TIERS_AND_DEVICES.md` (new), `docs/plans/phase-7a5/DECISIONS.md`,
`docs/plans/phase-7a5/W2-vulkan-decoder.md`, `docs/plans/phase-7a5/W3-guest-image.md`,
`docs/plans/phase-7a5/PROGRESS.md`.

**Why:** the documents still describe five GPUs, fourteen devices and a neutral default, and 7A.5
still plans around decision D9.

**Do:**

- [ ] `README.md`, roadmap table: add a row for Phase 6I, in the format of its neighbours, after
      the 7A.5 row: "GPU tiers v2 and device catalog: three Adreno tiers (710, 740, 840), eight
      devices, Custom GPU, new instances start as Galaxy S23 Ultra with Adreno 740", status in
      progress, with links to the plan and the design. In the Phase 6G row, append
      "Catalog superseded by Phase 6I." Do not rewrite other history rows.
- [ ] `README.md`, wherever it describes what the product offers today (not what a past phase
      delivered): replace the five-GPU and fourteen-device wording with the three tiers and eight
      devices, and link to `docs/GPU_TIERS_AND_DEVICES.md`.
- [ ] Create `docs/GPU_TIERS_AND_DEVICES.md` from `snippets/GPU_TIERS_AND_DEVICES.md.fragment`.
      Copy it as it is. The last line of its first section is the owner's to reword.
- [ ] `docs/BETA_STATUS_AND_BACKLOG.md`: item 11 (multi-Android version support) becomes
      "Android 10 light image alongside Android 16 (after Phase 7B)", with the content of decision
      D19: tiers Adreno 530, 640, 650, the Pixel XL, the feasibility proof first, Android 11 and
      12 dropped. Add Phase 6I where the document lists phases and their order: after 7A.5 W0,
      before 7A.5 W1.
- [ ] `docs/plans/phase-7a5/DECISIONS.md`:
  - row D9, Decided column, append: "2026-12-13: the first half is superseded by Phase 6I
    decision D17 (a new instance is a Galaxy S23 Ultra with Adreno (TM) 740; the neutral identity
    is the engineering baseline only). The Play flow stays opt-in."
  - row D6, Decided column, append: "2026-12-13: Phase 6I does not change the driverID logic.
    After D17, 'by default' means the engineering baseline."
  - Log: "2026-12-13: Phase 6I (`docs/plans/phase-6i/DECISIONS.md`, D17 to D26) supersedes the
    first half of D9. S2.8 and S3.6 carry a note."
- [ ] `docs/plans/phase-7a5/W3-guest-image.md`, directly under the heading
      `### S3.6 Identity policy (#11)`, add this block and change nothing else in the story:

      ```markdown
      > **Phase 6I note (2026-12-13).** The owner decided D17: a new instance is a Galaxy S23 Ultra
      > with Adreno (TM) 740, and the neutral identity is no longer offered. The list "Do, under
      > the plan's default" below is superseded. S3.6 still owes: the single policy switch with its
      > test, the template `docs/legal/identity-and-play-flow.md` with the owner's record and the
      > notice text, and the rule that nothing downloads or installs Play components without an
      > explicit user action. The example test "a new instance gets the neutral identity" no
      > longer applies: the default is tested in `host/tests/test_phase6i_unit.cpp`.
      ```

- [ ] `docs/plans/phase-7a5/W2-vulkan-decoder.md`, directly under the heading of story S2.8, add:

      ```markdown
      > **Phase 6I note (2026-12-13).** After decision D17 every instance has an identity: a tier
      > or a Custom entry. Where this story says "under an identity preset that the user chose
      > (S3.6)", read "under the instance's identity". The neutral driver name and device name
      > apply to the engineering baseline (no identity arguments), which the direct-boot path and
      > the baseline row of `[phase6h][gpu][hw]` use. Phase 6I did not change the `driverID` logic.
      ```

- [ ] `docs/plans/phase-7a5/PROGRESS.md`, Checkpoint table, "Next step": put "Phase 6I first
      (`docs/plans/phase-6i/PROGRESS.md`), then" in front of the existing text. Change no story
      row.
- [ ] Do not edit the dated plans and designs of earlier phases under `docs/plans/2026-12-0*` and
      `docs/design/2026-12-0*`. They are history.
- [ ] `python tools/check_hygiene.py` passes.

**Verify:**

```powershell
python tools\check_hygiene.py
git grep -n -F 'Default (Native QivPlayer)' -- README.md docs/GPU_TIERS_AND_DEVICES.md docs/BETA_STATUS_AND_BACKLOG.md
git diff --stat HEAD~1
```

The second command prints nothing. The third lists documents only.

**Done when:** a reader of `README.md`, the backlog and the 7A.5 plan sees three tiers, eight
devices, the new default, where Android 10 sits, and that D9 changed.

---

## G2 Owner gate: evidence check, then go

Stop after 6I.6 when every hosted check is `success` on the head commit. Send the owner this
report and wait. Do not start 6I.7 on silence, on a go for another commit, or on a go that does not
say that QivPlayer is closed.

```text
G2 request for <full head commit>

1. Hosted checks on <short commit>: <n> of <n> success, none skipped. <run links>
2. Unit tests: ~[hw] <cases> cases, <assertions> assertions, 0 failed, 0 skipped. [phase6i]: <cases>.
3. [hw] inventory: 90.
4. Changed expectations: <n> rows, all rule A or B. <link to the table>
5. Backup ..\qiv-deps\stage\pre-w1-cb568c0: the four hashes equal the recorded ones: yes / no.
6. Live stage ..\qiv-deps\stage\aosp16: <file, bytes, SHA-256> for every file.
7. Prebuilt apps the image build will pick up from ..\qiv-deps\apps\user and ..\qiv-deps\apps\priv:
   <file, bytes, SHA-256>, or "both directories are empty or missing".
8. Free space on the stage drive: <bytes>. Needed for the candidate copy: <bytes>.
9. On your go I run 6I.7 (image build into ..\qiv-deps\stage\aosp16-6i, the live stage is not
   written) and 6I.8 (one RED run on the live image, then all 43 non-soak filters on the candidate).
   Expected time: <estimate>.

Please check items 5 to 7 yourself, then reply:
"Go 6I image and hardware on <short commit>. My QivPlayer is closed."
```

Item 7 matters: `tools/build_aosp16.sh` bakes every APK under `..\qiv-deps\apps\user` and
`..\qiv-deps\apps\priv` into the image. If those directories changed since the live image was
built, the candidate image differs from the live one by more than this phase. The owner decides
whether that is wanted. Do not move or delete anything there.

---

## 6I.7 Candidate image

**Changes:** `docs/plans/phase-6i/PROGRESS.md` only. Nothing under the repository is built into the
live stage.

**Why:** 6I.4 changed a guest source. The image the hardware gate boots has to contain it (D25).

**Do, in one PowerShell 5.1 session at the repository root:**

```powershell
$ErrorActionPreference = 'Stop'
$Live = (Resolve-Path '..\qiv-deps\stage\aosp16').Path
$Cand = Join-Path (Split-Path $Live -Parent) 'aosp16-6i'

if (Get-Process -Name qivplayer -ErrorAction SilentlyContinue) { throw 'qivplayer.exe is running: not run' }
if (Test-Path -LiteralPath $Cand) { throw "$Cand already exists: stop and report" }
if (git status --porcelain) { throw 'the worktree is dirty: not run' }
$Head = git rev-parse HEAD
"head under build: $Head"   # must be the commit of the owner's go

function Get-StageHashes([string]$Dir) {
    $root = (Resolve-Path -LiteralPath $Dir).Path
    Get-ChildItem -LiteralPath $root -File -Recurse | Sort-Object FullName | ForEach-Object {
        [pscustomobject]@{
            Name   = $_.FullName.Substring($root.Length + 1)
            Bytes  = $_.Length
            Sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $_.FullName).Hash
        }
    }
}

$liveBefore = Get-StageHashes $Live
$liveBefore | Format-Table -AutoSize

$need = 2 * ($liveBefore | Measure-Object -Property Bytes -Sum).Sum
$free = (Get-PSDrive -Name $Live.Substring(0, 1)).Free
if ($free -lt $need) { throw "not enough free space: $free bytes free, $need needed" }

# Seed the candidate with a copy of the live stage. The build then replaces what it rebuilds and
# keeps the userdata template, because the script preserves an existing userdata.ext4.img.
robocopy $Live $Cand /E /COPY:DAT /R:1 /W:1 /NFL /NDL /NP | Out-Null
if ($LASTEXITCODE -ge 8) { throw "robocopy failed with exit code $LASTEXITCODE" }
if (Compare-Object $liveBefore (Get-StageHashes $Cand) -Property Name, Sha256) {
    throw 'the candidate seed differs from the live stage'
}

$repo = (Get-Location).Path
$RepoWsl = '/mnt/' + $repo.Substring(0, 1).ToLower() + ($repo.Substring(2) -replace '\\', '/')
$CandWsl = '/mnt/' + $Cand.Substring(0, 1).ToLower() + ($Cand.Substring(2) -replace '\\', '/')
$clock = [System.Diagnostics.Stopwatch]::StartNew()
wsl.exe -d Ubuntu -- bash -lc "cd '$RepoWsl' && bash tools/build_aosp16.sh -j 12 --stage-dir '$CandWsl'"
if ($LASTEXITCODE -ne 0) { throw "the image build failed with exit code $LASTEXITCODE" }
$clock.Stop()
"build wall time: $($clock.Elapsed)"

$candAfter = Get-StageHashes $Cand
$liveAfter = Get-StageHashes $Live
if (Compare-Object $liveBefore $liveAfter -Property Name, Sha256) { throw 'the live stage changed: stop and report' }
Compare-Object $liveBefore $candAfter -Property Name, Sha256 -IncludeEqual | Sort-Object Name | Format-Table -AutoSize
```

- [ ] Do not pass any other option to the build script. Never set `OVERWRITE_USERDATA`. Never pass
      the live directory to `--stage-dir`.
- [ ] If the build fails: stop, report the last 40 lines of its output, and leave the candidate
      directory as it is. Do not retry with other options.
- [ ] Fill the "Image record" table in `PROGRESS.md`: the three hash columns, the build command,
      the wall time, and whether the build was incremental.

**Expected:** in the candidate, `vendor.erofs.img` has a new hash (the GL library and the Vulkan
ICD live there) and `userdata.ext4.img` has the old one. `system.erofs.img` and
`android-ramdisk.cpio.gz` may or may not change: record it. The live stage has the same hashes
before and after.

**Done when:** the candidate exists, the table is filled, and the live stage is proven unchanged.

---

## 6I.8 Hardware gate and UI acceptance

**Changes:** `docs/plans/phase-6i/PROGRESS.md` only.

**Why:** the proof that the catalog, the default identity, the Custom path and the two new guest
rows work on the real stack, and that nothing else moved.

**Before you start:**

- [ ] No `qivplayer.exe` is running. `git status --porcelain` is empty. `git rev-parse HEAD` is
      the commit of the owner's go.
- [ ] Every test file that boots the Android image reads the stage directory from
      `QIV_AOSP_STAGE_DIR` before any other location:
      `git grep -l QIV_AOSP_STAGE_DIR -- host/tests` lists ten files (`test_phase4_aosp_boot.cpp`,
      `test_phase5_gaming_stack.cpp`, `test_phase6a_consumer_android.cpp`,
      `test_phase6b_reliability.cpp`, `test_phase6d_soak.cpp`,
      `test_phase6e_consumer_polish.cpp`, `test_phase6f_hw.cpp`, `test_phase6g_hw.cpp`,
      `test_phase6h_hw.cpp`, `test_phase7a_hw.cpp`). Open each `find_stage_dir` and confirm the
      order. If a hardware test boots the image from a fixed path, stop and report: its result
      would describe the old image.

**Step 1, RED on the live image (about three minutes):**

```powershell
Remove-Item Env:QIV_AOSP_STAGE_DIR -ErrorAction SilentlyContinue
$env:QIV_REQUIRE_PHASE6H_HW = '1'
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6h][gpu][hw]" -r console
```

Expected: the `baseline` row passes, then the test fails inside the `custom_adreno_530` row,
at the GL version check or at the Vulkan device id check (`84082690` is not in `cmd gpu vkjson`).
Record the failing line. This shows that the hardware assertion cannot pass without the new image.
If it passes, or fails anywhere else, stop and report.

**Step 2, the gate on the candidate image:**

```powershell
$env:QIV_AOSP_STAGE_DIR = (Resolve-Path '..\qiv-deps\stage\aosp16-6i').Path
```

Then run the D16 block from `docs/plans/2026-12-12-phase-7a5-hardening.md` (all `QIV_REQUIRE_*`
switches, 43 non-soak filters, one JUnit report per filter, failures recorded and the run
continued). Follow its timing rule and its machine-state logging as they stand on `main`.

- [ ] All 43 filters run in one session on one commit. Do not stop at a failure.
- [ ] Fill the "Hardware gate" table in `PROGRESS.md`: one line per filter.
- [ ] If a filter fails: record it, finish the others, report. Do not change product or test code
      to make it pass without telling the owner first, because a code change makes the whole run
      stale. A timing-only failure follows the D16 rerun rule.
- [ ] Hash the live stage once more and compare with the 6I.7 record.

Expected: 43 of 43 pass, no skip outside the D16 allow-list (`[phase6a][gms][hw]` and
`[phase6b][gms][hw]`). `[phase6h][gpu][hw]` runs seven rows and takes about twelve minutes.

**Step 3, UI acceptance by the owner:**

The owner looks at the real settings screen. Give the owner one command that starts the built
`qivplayer.exe` with an empty, isolated `--instances-dir` under `%TEMP%` and with
`QIV_AOSP_STAGE_DIR` set to the candidate, and this checklist. Do not use the owner's instances.

```text
UI acceptance for <short commit>

1. First start creates one instance. Settings, Model tab.
   Device shows: Samsung Galaxy S23 Ultra (SM-S918B).
   GPU shows: Medium (Default): Adreno (TM) 740.
   Under the GPU list: Reported: Qualcomm / Adreno (TM) 740.
2. Open the Device list. Groups, in this order:
   High Tier (Adreno 840): Galaxy S26 Ultra, OnePlus 15, Xiaomi 17.
   Medium Tier (Adreno 740): Galaxy S23 Ultra, OnePlus 11, Xiaomi 13, Galaxy Tab S9 Ultra.
   Low Tier (Adreno 710): Galaxy A36 5G.
   Then Custom. There is no "QivPlayer (Default)" and no "Base Model".
3. Open the GPU list: Low: Adreno (TM) 710, Medium (Default): Adreno (TM) 740,
   High: Adreno (TM) 840, then Custom... There is no "Default (Native QivPlayer)".
4. Choose Custom... Clear Renderer, press Apply: the dialog stays open with an error line.
   Enter Qualcomm and Adreno (TM) 530, press Apply: the line reads
   Reported: Qualcomm / Adreno (TM) 530 and the list shows Custom.
5. Choose Galaxy A36 5G in the Device list: RAM, storage, CPU and GPU do not change.
   Press "Apply Recommended GPU": the GPU becomes Low: Adreno (TM) 710.
6. Save, restart the instance. In Android: Settings, About phone shows the model SM-A366B.

Reply "UI accepted" or list what is wrong.
```

- [ ] Record the owner's exact reply in `PROGRESS.md`. No reply is not an acceptance.
- [ ] Delete the temporary instances directory afterwards.

**Done when:** the RED line is recorded, 43 of 43 passed on one commit against the candidate, the
live stage is unchanged, and the owner wrote "UI accepted".

---

## 6I.9 Close-out

**Changes:** the tracker, the follow-ups and the pull request description.

**Do:**

- [ ] `docs/plans/phase-6i/PROGRESS.md`: every story `done` with commit and evidence, the
      Checkpoint table filled, "Waiting on the owner for: review and merge".
- [ ] `docs/plans/phase-6i/FOLLOW-UPS.md`: add what the work showed. One line each.
- [ ] Push. Wait for the hosted run on the new head. Record it only after it has finished.
- [ ] Pull request description: the ten phase-gate answers from the plan, each with yes or no and
      the evidence; the "Changed expectations" table; the "Image record" table; the "Hardware
      gate" table; the RED line of 6I.8; the owner's UI reply; and
      `git diff --stat <gate commit>..HEAD`, which must list documents only.
- [ ] Keep the pull request a draft. Do not merge. Do not mark the README row as completed: that
      happens after the promotion.
- [ ] Report to the owner: branch, head commit, the ten answers in one line each, and the two
      things still open for the owner: the merge, and the promotion of the candidate image.

**Done when:** the owner has everything needed to decide, in the pull request, without asking.
