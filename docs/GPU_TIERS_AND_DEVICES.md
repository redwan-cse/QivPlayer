<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# GPU tiers and device models

Every QivPlayer instance tells Android apps which phone and which GPU it is. You choose both in
Settings, on the Model tab.

- **Device model** sets the brand, manufacturer, model and device code that apps read.
- **GPU model** sets the vendor and renderer names that apps read through OpenGL ES and Vulkan.

These are names. They decide which options an app offers you. They do not make rendering faster or
slower: speed and features come from your PC and from the renderer you chose in Settings.

Device and GPU presets are simulated compatibility profiles referencing existing hardware. They do
not represent genuine physical devices or guarantee equivalent hardware performance. Samsung,
OnePlus, Xiaomi, Qualcomm, Adreno and other third-party trademarks belong to their respective
owners. QivPlayer is not affiliated with or endorsed by these companies. See [NOTICE.md](../NOTICE.md)
and [docs/legal/identity-and-play-flow.md](legal/identity-and-play-flow.md) for the full trademark
attributions and owner identity policy (`D9` / `S3.6`).

## GPU tiers

| Tier | GPU model | Found in | Good for |
|---|---|---|---|
| Low | Adreno (TM) 710 | Snapdragon 6 Gen 3 and 7s Gen 2 phones | Apps and games that should pick lighter settings |
| Medium (Default) | Adreno (TM) 740 | Snapdragon 8 Gen 2 phones | Most games. This is what a new instance uses |
| High | Adreno (TM) 840 | Snapdragon 8 Elite Gen 5 phones | Games that unlock their highest settings by GPU name |
| Custom | Any vendor and renderer you type | | A GPU that is not in the list |

## Devices

| Tier | Device | Model | Device code |
|---|---|---|---|
| High (Adreno 840) | Samsung Galaxy S26 Ultra | SM-S948B | m3q |
| High (Adreno 840) | OnePlus 15 | CPH2747 | OP60FFL1 |
| High (Adreno 840) | Xiaomi 17 | 25113PN0EG | pudding |
| Medium (Adreno 740) | Samsung Galaxy S23 Ultra | SM-S918B | dm3q |
| Medium (Adreno 740) | OnePlus 11 | CPH2449 | OP594DL1 |
| Medium (Adreno 740) | Xiaomi 13 | 2211133G | fuxi |
| Medium (Adreno 740) | Samsung Galaxy Tab S9 Ultra | SM-X910 | gts9uwifi |
| Low (Adreno 710) | Samsung Galaxy A36 5G | SM-A366B | a36xq |
| Custom | Any brand, manufacturer, model and device code you type | | |

Choosing a device never changes RAM, storage, CPU or GPU. The Model tab offers them as one-click
suggestions, including "Apply Recommended GPU".

## A new instance

Under QivPlayer's `PresetsOptIn` policy (`S3.6`, `D9`), a new instance retains **Samsung Galaxy S23
Ultra** with **Adreno (TM) 740** (`D17`) as its default reference configuration, while booting with
neutral `QivPlayer` virtual hardware identity until you explicitly opt in on the **Model** tab
(either by enabling **Activate Device & GPU Identity Overrides** or by choosing a preset / custom
profile). QivPlayer always preserves its own genuine AOSP `ro.build.fingerprint` and truthful
Vulkan driver identity, and never spoofs device certification, attestation, or Play Integrity.
A change takes effect the next time the instance starts.

## Custom

- Device: choose **Custom** in the Device list, or press **Edit...**, and fill in Brand,
  Manufacturer, Device Model and Device Code.
- GPU: choose **Custom...** in the GPU list and fill in Vendor and Renderer.
- Allowed characters: A-Z, a-z, 0-9, space, `.`, `_`, `-`, `+`, `(`, `)`.
- Lengths: brand, manufacturer, device code and GPU vendor up to 32 characters. Model and GPU
  renderer up to 48.

The Android image also knows the Vulkan device id and the OpenGL ES version string of these
renderers: Adreno (TM) 530, 540, 640, 710, 740 and 840. Any other renderer is reported by name.

### Example: Google Pixel XL

| Field | Value |
|---|---|
| Brand | `google` |
| Manufacturer | `Google` |
| Device Model | `Pixel XL` |
| Device Code | `marlin` |
| GPU Vendor | `Qualcomm` |
| GPU Renderer | `Adreno (TM) 530` |

The Pixel XL is planned to become a catalog device with the Android 10 image, after Phase 7C.

## Instances created before this catalog

Older versions offered other devices, other GPU tiers and a neutral "QivPlayer" identity. An
instance that used one of them opens with a current identity. Your apps, your data, the instance
name and the device name are not touched.

| Before | Now |
|---|---|
| GPU "Default (Native QivPlayer)", Adreno 640, 650, 618 or 750 | Medium (Default): Adreno (TM) 740 |
| GPU Adreno 540 or 530 | Low: Adreno (TM) 710 |
| GPU Adreno 830 | High: Adreno (TM) 840 |
| Device "QivPlayer (Default)", Galaxy S10, Pixel 4 | Samsung Galaxy S23 Ultra |
| Device OnePlus 7T, OnePlus 12 | OnePlus 11 |
| Device Galaxy S8, Pixel 2, OnePlus 5T | Samsung Galaxy A36 5G |
| Custom | Unchanged |

Because the instance now reports another phone, an app or an account may treat it as a new device
the next time it starts. To keep reporting the old phone, enter its values as a Custom identity.

## For developers

`InstanceConfig{}` still holds the neutral values. With them — or whenever `kIdentityPolicy` is
`PresetsOptIn` (default) with `identity_overrides_enabled == false`, or `NeutralOnly` — the launch
plan adds no OEM `ro.product.*` or GPU identity arguments and the image reports its own neutral
names. Build-time policy is controlled via `-DQIV_IDENTITY_POLICY=PresetsOptIn|NeutralOnly|PresetsDefault`
(`PresetsDefault` is rejected in `Release` builds). The rules are in `host/app/device_presets.hpp`,
the owner legal/policy decisions in `docs/legal/identity-and-play-flow.md`, and the catalog
decisions in `docs/plans/phase-6i/DECISIONS.md`.
