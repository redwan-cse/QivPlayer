<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Identity Presets and Opt-In Play Store Flow — Owner Legal & Policy Record

**Status:** Template awaiting owner review and sign-off (`Phase 7A.5 S3.6`, Issue `#11`, Decisions `D9` & Phase 6I `D17`).  
**Scope:** This document records what QivPlayer's code currently does and lists the legal/policy questions that only the project owner can answer. No legal conclusions are pre-filled here.

---

## 1. Current Factual Behavior in Code (Verified at Wave 3)

- **Single compile-time policy switch:** `qiv::app::kIdentityPolicy` in [host/app/device_presets.hpp](../../host/app/device_presets.hpp) (`NeutralOnly`, `PresetsOptIn`, `PresetsDefault`). Currently set to `IdentityPolicy::PresetsDefault` per owner decision Phase 6I `D17` (a one-line change switches to `NeutralOnly` or `PresetsOptIn`).
- **Device & GPU identity catalog:** [host/app/device_presets.cpp](../../host/app/device_presets.cpp) defines 8 device presets (Samsung, OnePlus, Xiaomi) and 3 Qualcomm Adreno GPU presets (`710`, `740`, `840`), plus user-entered `Custom` strings. New instances default to `Samsung Galaxy S23 Ultra (SM-S918B)` + `Adreno (TM) 740`.
- **What guest properties are set (Option A):**
  - `ro.product.{brand,manufacturer,model,device,name}` and GL `GL_VENDOR`/`GL_RENDERER` reflect the selected preset (or custom values) passed via kernel command line.
  - `ro.build.fingerprint` remains QivPlayer's own AOSP 16 build fingerprint (not cloned from an OEM certified ROM).
  - Vulkan `VkPhysicalDeviceProperties::deviceName` is neutral `"QivPlayer Virtual Vulkan GPU"`, `VkPhysicalDeviceDriverProperties::driverName` is `"QivPlayer"`, and `conformanceVersion` is `{0, 0, 0, 0}` (`S2.8`, `D6`).
- **Base image & Play Store flow:**
  - Base `system.erofs.img` is 100% GMS-free AOSP 16.
  - `GmsOverlayInstaller` ([host/app/gms_installer.cpp](../../host/app/gms_installer.cpp)) performs **zero** automatic or background downloads. Both `start_sdk_install()` and `start_local_source_install()` refuse to start unless `req.disclaimer_accepted == true`.
  - CLI `--install-gms` requires explicit `--accept-gms-disclaimer` ([host/app/main.cpp](../../host/app/main.cpp)).
  - UI modal ([host/shell/imgui_overlay.cpp](../../host/shell/imgui_overlay.cpp)) requires the user to explicitly open the Play Store dialog, check the Terms of Service & disclaimer checkbox (default unchecked), and click install.

---

## 2. Questions for the Owner to Answer

### Q1. Use of OEM manufacturer, brand, and model names in presets
- Under what trademark / nominative-use position (if any) may QivPlayer distribute built-in presets naming Samsung, OnePlus, Xiaomi, and Qualcomm Adreno, and default new instances to `Samsung Galaxy S23 Ultra` + `Adreno (TM) 740` (`D17`)?
- **Owner answer:** *(TBD — owner to complete)*

### Q2. What `ro.build.fingerprint` and `ro.product.*` claim
- Is QivPlayer's Option A split (overriding `ro.product.*` for app layout/graphics compatibility while preserving QivPlayer's own AOSP `ro.build.fingerprint` and neutral Vulkan driver identity) approved for distribution, or should `kIdentityPolicy` be switched to `PresetsOptIn` or `NeutralOnly` for public releases?
- **Owner answer:** *(TBD — owner to complete)*

### Q3. Terms governing the opt-in Play Store flow on an uncertified device
- What terms apply when a user instructs QivPlayer to fetch Google's Android 16 Play Store SDK image from `dl.google.com` (or imports a local archive) and runs it on an uncertified emulator instance?
- Should the Play Store flow remain available in public builds behind explicit user consent, or be restricted/disabled in shipping releases?
- **Owner answer:** *(TBD — owner to complete)*

### Q4. Exact user-facing notice and disclaimer text
- Review the current Play Store modal notice in `host/shell/imgui_overlay.cpp` (lines 2426–2437) and confirm or replace the exact wording to show users (both for the Play Store opt-in flow and, if desired, for device/GPU identity preset selection):
  > *(Owner: paste approved notice wording here, or write "current modal wording approved")*

---

## 3. Owner Sign-Off

| Field | Value |
|---|---|
| Owner | *(TBD)* |
| Date | *(TBD)* |
| Approved `kIdentityPolicy` for public builds | *(TBD: `PresetsDefault` / `PresetsOptIn` / `NeutralOnly`)* |
| Approved Play Store flow status | *(TBD)* |
| Follow-up code changes required | *(TBD)* |
