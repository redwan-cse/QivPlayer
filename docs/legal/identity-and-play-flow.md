<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Identity Presets and Opt-In Play Store Flow — Owner Legal & Policy Record

**Status:** Approved and enforced (`Phase 7A.5 S3.6`, Issue `#11`, Decisions `D9` & Phase 6I `D17`).  
**Scope:** Records what QivPlayer's code enforces at build time and runtime, together with the project owner's policy decisions (`Q1`–`Q4`) and sign-off. This is a provisional product policy subject to legal review before public distribution.

---

## 1. Current Factual Behavior in Code (Enforced at `S3.6`)

- **Build-time and runtime identity policy (`Q1`, `Q2`):**
  - `qiv::app::kIdentityPolicy` in [host/app/device_presets.hpp](../../host/app/device_presets.hpp) is configured via CMake option `-DQIV_IDENTITY_POLICY=PresetsOptIn|NeutralOnly|PresetsDefault` in [CMakeLists.txt](../../CMakeLists.txt).
  - **Default & initial public releases:** `IdentityPolicy::PresetsOptIn` (with `IdentityPolicy::NeutralOnly` retained as a fallback release policy; `CMakeLists.txt` rejects `PresetsDefault` with `FATAL_ERROR` when `CMAKE_BUILD_TYPE=Release`).
  - **Device & GPU catalog:** [host/app/device_presets.cpp](../../host/app/device_presets.cpp) defines 8 device presets (Samsung, OnePlus, Xiaomi) and 3 Qualcomm Adreno GPU presets (`710`, `740`, `840`), plus user-entered `Custom` strings. New instances retain `D17` (`Samsung Galaxy S23 Ultra` + `Adreno (TM) 740`) as the default reference configuration with `identity_overrides_enabled = false`.
  - **Option A boot-time behavior (`build_android_launch_plan` in [host/app/instance_manager.cpp](../../host/app/instance_manager.cpp)):**
    - While `identity_overrides_enabled == false` (the default on new and migrated instances under `PresetsOptIn`), **zero** `androidboot.qiv_{brand,manufacturer,model,device,gpu_vendor,gpu_renderer}` overrides are emitted; Android boots with neutral `QivPlayer` virtual hardware identity.
    - Following explicit user opt-in in Device Settings (selecting a preset/custom identity or enabling `"Activate Device & GPU Identity Overrides (Compatibility Testing)"`), supported `ro.product.*` and GPU renderer/vendor overrides are passed on the kernel command line for legitimate application layout and graphics compatibility testing.
    - Under `IdentityPolicy::NeutralOnly`, `should_emit_identity_overrides(...)` always returns `false` and the Settings UI disables preset/custom controls.
    - `ro.build.fingerprint` always remains QivPlayer's own AOSP 16 build fingerprint. QivPlayer never spoofs device certification, hardware-backed attestation, Play Integrity results, DRM, or anti-cheat verification.
    - Vulkan `VkPhysicalDeviceProperties::deviceName` is neutral `"QivPlayer Virtual Vulkan GPU"` on the baseline, `VkPhysicalDeviceDriverProperties::driverName` is `"QivPlayer"`, and `conformanceVersion` is `{0, 0, 0, 0}` (`S2.8`, `D6`).
- **Base image & experimental Play Store flow (`Q3`):**
  - Base `system.erofs.img` is 100% GMS-free AOSP 16; no proprietary Google binaries are bundled, mirrored, redistributed, or modified.
  - Controlled by CMake option `QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW` in [CMakeLists.txt](../../CMakeLists.txt) and `qiv::app::kExperimentalPlayFlowEnabled` / `qiv::app::kPlayFlowPolicy` in [host/app/gms_installer.hpp](../../host/app/gms_installer.hpp):
    - **Public production builds (`CMAKE_BUILD_TYPE=Release`):** `QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=OFF` (`PlayFlowPolicy::Disabled`), and forcing `ON` in `Release` fails configure with `FATAL_ERROR`. At runtime, `GmsOverlayInstaller::start_sdk_install()` / `start_local_source_install()`, `build_android_launch_plan()` (refuses `gms_overlay_path`), CLI `--install-gms` / `--gms-overlay`, and the ImGui top bar / Settings / modal controls all refuse and disable the Play flow.
    - **Internal developer builds (non-Release):** `PlayFlowPolicy::DeveloperOptIn` permits authorized internal testing only where permitted by the applicable Google SDK and package-specific licenses, strictly behind explicit user consent (`req.disclaimer_accepted == true` and CLI `--accept-gms-disclaimer`; zero background downloads).
- **User-facing notices & trademark attributions (`Q1`, `Q4`):**
  - Trademark attributions are included in [NOTICE.md](../../NOTICE.md), [docs/GPU_TIERS_AND_DEVICES.md](../GPU_TIERS_AND_DEVICES.md), [README.md](../../README.md), and the Settings -> Model & GPU UI in [host/shell/imgui_overlay.cpp](../../host/shell/imgui_overlay.cpp).
  - The Play Store modal title, disclaimer text, consent checkbox, and Device/GPU preset notice in [host/shell/imgui_overlay.cpp](../../host/shell/imgui_overlay.cpp) match the owner's verbatim `Q4` text below.

---

## 2. Owner Decisions (`Q1`–`Q4`)

### Q1. Use of OEM manufacturer, brand, and model names in presets

**Owner answer:**

- Approve the use of Samsung, OnePlus, Xiaomi, Qualcomm Adreno and other OEM names under a nominative/referential trademark-use position, solely for identifying reference hardware and compatibility profiles.
- Retain D17 (`Samsung Galaxy S23 Ultra` + `Adreno (TM) 740`) as the default reference preset for supported Android versions.
- Do not use unauthorized OEM logos, proprietary firmware, branded artwork or marketing materials.
- Do not imply OEM affiliation, endorsement, certification or genuine physical hardware.
- Include trademark attribution in `NOTICE.md`, documentation and the relevant UI.

This is a provisional product policy subject to legal review before public distribution.

### Q2. What `ro.build.fingerprint` and `ro.product.*` claim

**Owner answer:**

- Retain Option A as the device compatibility architecture.
- Set `kIdentityPolicy` to `PresetsOptIn` for initial public releases.
- Preserve QivPlayer's own AOSP `ro.build.fingerprint`, virtual hardware identity and truthful Vulkan driver information.
- Allow supported `ro.product.*` overrides following explicit user selection for legitimate application layout and graphics compatibility testing.
- Keep D17 as the default reference configuration, without automatically activating OEM identity overrides.
- Do not spoof device certification, hardware-backed attestation, Play Integrity results, DRM or anti-cheat verification.
- Retain `NeutralOnly` as a fallback release policy.

### Q3. Terms governing the opt-in Play Store flow

**Owner answer:**

Retain the Play Store integration architecture, but restrict its availability until licensing requirements are resolved.

- Ship a clean AOSP base without proprietary Google applications or services.
- Keep the experimental Play Store integration disabled in public production builds until the applicable licensing and usage permissions have been verified.
- Allow internal developer testing only where permitted by the applicable Google SDK and package-specific licenses.
- Do not bundle, mirror, redistribute or modify proprietary Google binaries without authorization.
- Treat direct downloads from `dl.google.com` and user-provided local archives as subject to their respective licenses. Explicit user consent alone does not establish redistribution or usage rights.
- Review the Android SDK License Agreement, Google Terms of Service, Google Play Terms of Service and applicable GMS licensing requirements.
- Re-enable the public opt-in feature only after confirming that QivPlayer's intended usage is permitted.

### Q4. Exact user-facing notice and disclaimer text

**Owner answer:**

Replace the current modal wording in `host/shell/imgui_overlay.cpp` with the following:

**Google Play Integration — Experimental**

> QivPlayer is an independent Android emulator and is not Google Play Protect certified. Its base AOSP system image does not include proprietary Google applications or services.
>
> Google Play components are subject to separate licensing requirements. Where permitted, users may obtain or import compatible components for authorized use.
>
> Google Play, account sign-in, application compatibility and device integrity verification are not guaranteed. QivPlayer does not bypass Google's certification or security requirements.

**Consent checkbox:**

> I have reviewed the applicable Google terms and confirm that my intended use is authorized.

**Device/GPU preset notice:**

> Device and GPU presets are simulated compatibility profiles referencing existing hardware. They do not represent genuine physical devices or guarantee equivalent hardware performance. Samsung, OnePlus, Xiaomi, Qualcomm, Adreno and other third-party trademarks belong to their respective owners. QivPlayer is not affiliated with or endorsed by these companies.

**Implementation instruction:** Document all four decisions and enforce the corresponding public-release restrictions through build-time configuration and runtime policy checks.

---

## 3. Owner Sign-Off

| Field | Value |
|---|---|
| Owner | `redwan-cse` |
| Date | `2026-12-16` |
| Approved `kIdentityPolicy` for public builds | `PresetsOptIn` (default; `NeutralOnly` retained as fallback release policy; `PresetsDefault` rejected in `Release`) |
| Approved Play Store flow status | Disabled in public production (`Release`) builds (`QIV_ENABLE_EXPERIMENTAL_PLAY_FLOW=OFF`); internal developer opt-in testing only where permitted by applicable licenses pending legal/licensing review |
| Implemented enforcement & documentation | Build-time CMake guards (`CMakeLists.txt`), runtime policy checks (`device_presets`, `instance_manager`, `gms_installer`, `main`, `imgui_overlay`), verbatim `Q4` UI wording, and trademark attributions (`NOTICE.md`, `docs/GPU_TIERS_AND_DEVICES.md`, `README.md`, `host/shell/imgui_overlay.cpp`) |
