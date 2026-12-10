# QivPlayer Phase 6A Design: Consumer Android Experience

**Date:** 2026-12-07  
**Status:** Implemented & Verified (Phase 6A Complete on `main`)  
**Parent Roadmap:** [Master Engineering Roadmap (Phases 0–6)](../plans/2026-12-05-roadmap-phases-0-to-6.md)  
**Predecessor:** Phase 5 Gaming Stack (`d311ad2` on `main`, 79/79 CTests passing)  
**Successor:** Phase 6B Dual-Target Scaling, Persistent Shader Cache & 2-Hour Soak Tests

---

## 1. Intent & Why

Phase 5 proved QivPlayer's core gaming engine (Digitalis ARM64 + `berberis.pcache`, Vulkan 1.3 ICD, ASTC/ETC2→BC7 GPU transcoding, Raw Input keymapping, WASAPI audio, and driverless `qiv_net` NAT). However, the guest Android 16 image still looks and behaves like a bare developer board:

- Networking appears as **Ethernet (`eth0`)** instead of **Wi-Fi** with a realistic home-router SSID, which causes mobile games that check `TRANSPORT_WIFI` (or flag `TRANSPORT_ETHERNET` as an emulator) to refuse asset downloads or launch.
- No **SIM / carrier** is reported (`ro.radio.noril=yes`), breaking apps and games that query `TelephonyManager` (`SIM_STATE_READY`, carrier name, MCC/MNC).
- No **System WebView**, **Browser**, **Gallery**, or **Contacts** are preinstalled, breaking in-app WebView OAuth logins and leaving users unable to browse or manage media out of the box.
- User-facing device branding leaks the host architecture (`QivPlayer x86_64`) instead of a clean consumer device name (`QivPlayer`).
- There is no clean legal path for users to run **Google Play Store** locally, nor a **Multi-Instance Manager** / **App Cloner** workflow for running multiple accounts or game profiles.

**Goal of Phase 6A:** Deliver a MuMu-class consumer Android 16 experience—built 100% clean-room on upstream Linux 6.1 LTS and AOSP 16—while preserving QivPlayer's hard engineering invariants (`<1.0%` idle host CPU, `0` HLT exits, `0` presentation CPU readbacks, `ro.adb.secure=1` loopback-only ADB, zero proprietary Google/third-party blobs in GitHub).

---

## 2. Goals, Non-Goals, and Anti-Goals

### Goals
1. **Clean Consumer Branding:** Remove `x86_64` from all user-visible Android device strings (`PRODUCT_MODEL := QivPlayer`, clean hostname/settings labels), with optional per-instance model customization.
2. **Virtual Wi-Fi with Realistic Router SSID (`wlan0`):** Wrap `qiv_net` in Linux 6.1's `virt_wifi` (`CONFIG_CFG80211=y`, `CONFIG_VIRT_WIFI=y`) with a kernel cmdline SSID override (`virt_wifi.ssid=`) so Android auto-connects to a persistent per-instance home-router SSID (e.g. `Tenda_092f08c1f0ea`, `TP-Link_5G_A4F2C1`, `ASUS_5G_81C0`) over `TRANSPORT_WIFI` with a full Wi-Fi status bar icon and `0.0%` idle radio polling. Keep `--net-mode ethernet` as an explicit fallback/CI option.
3. **Virtual SIM & Carrier Emulation (`SIMs: T-Mobile`):** Integrate a lightweight, event-driven AOSP 16 AIDL Radio HAL (`hardware/interfaces/radio/aidl/minradio`) reporting `SIM_STATE_READY`, configurable carrier name / MCC+MNC (defaulting to `T-Mobile`, `310260`), synthetic IMEI/IMSI, and LTE/5G signal bars in Status Bar and `Settings → Network & internet → SIMs`.
4. **Essential Consumer Android Apps & WebView:** Bundle AOSP 16's **Chromium 141 Android System WebView** (`external/chromium-webview`), **`Browser2`** (WebView-backed Chromium browser), **`Gallery2`**, and **`Contacts`** alongside existing `Settings` and `Files`.
5. **Built-In Genymotion-Style 1-Click Google Play Store Widget (Read-Only Local GMS Overlay):**
   - Keep the public QivPlayer repository and base `system.erofs.img` **100% free of proprietary Google binaries**.
   - Provide a **1-click `"Install Google Play Store"` widget** directly inside QivPlayer's ImGui toolbar/Device Manager (mirroring Genymotion's Open GApps widget flow):
     1. Clicking opens a **disclaimer & license acceptance dialog** clearly stating that Google Play Services / Play Store are proprietary software not distributed by QivPlayer and fetched directly on the user's behalf under Google's Android SDK License (or loaded from a user-selected local GApps ZIP).
     2. Once accepted, `qivplayer.exe` downloads Google's official public Android 16 SDK `google_apis_playstore;x86_64` package directly via WinHTTP (parsing `dl.google.com/android/repository/sys-img/google_apis_playstore/sys-img2-3.xml`, showing live progress, and verifying the manifest checksum)—with **zero WSL or `sdkmanager` CLI requirement** for Windows end-users.
     3. A brief (<5 s) headless QivPlayer Linux 6.1 microVM worker mounts the downloaded image read-only, formats a dedicated `gms_overlay.ext4.img`, extracts ONLY the minimal Play Store (`Phonesky`), GMS Core (`PrebuiltGmsCore`), GSF (`GoogleServicesFramework`), and privileged-permission/sysconfig XMLs (excluding YouTube, Maps, Play Games, etc.), preserves SELinux labels, and cleans up the temporary download.
     4. Normal boot attaches `gms_overlay.ext4.img` strictly **read-only** as `/dev/block/qiv_blk3` and stacks it cleanly via read-only Linux `overlayfs` onto `/system/product` (and `/system/system_ext` when present) before Zygote and `PackageManagerService` start.
   - Also provide a headless CLI script (`tools/install_playstore_overlay.ps1` / `.sh`) using the exact same allowlist for scripted developer/local verification.
   - Install and live-verify Play Store launch & HTTPS connectivity locally during Phase 6A verification (never committing Google binaries or `gms_overlay.ext4.img` to Git).
6. **Multi-Instance Manager & In-Guest App Cloner:**
   - **Host Multi-Instance Manager:** Per-instance `instance.json` + `userdata.ext4.img` sharing the single read-only `system.erofs.img`, `vendor.erofs.img`, and optional `gms_overlay.ext4.img` across instances, accessible via CLI (`--instance`, `--create-instance`, `--clone-instance`, `--list-instances`) and a Dear ImGui **Instances** window/panel.
   - **In-Guest App Cloner:** Use Android 16's native `USER_TYPE_PROFILE_CLONE` (`pm create-user --profileOf 0 --user-type android.os.usertype.profile.CLONE`) backed by a lightweight launcher app (`QivAppCloner`) so users can clone any installed user app side-by-side inside a single instance.

### Non-Goals (Explicitly Deferred)
- **KernelSU / Root Management UI:** Explicitly deferred by the user to a later milestone.
- **Google Play Games / Full GMS Suite (YouTube, Maps, Assistant, Android Auto):** Excluded from the minimal Play Store overlay to minimize RAM and background wakeups.
- **Google Play Integrity / SafetyNet Bypass or Spoofing:** Out of scope; QivPlayer provides clean standard AOSP/SDK behavior without attestation bypasses.
- **Phase 6B Scaling & Soak:** 2-hour 4 GB laptop and 1440p/4K 120 FPS desktop soak tests, persistent ANGLE/Vulkan shader disk cache, and full BISE ASTC expansion remain in Phase 6B.

### Anti-Goals (Failure Modes Even If Features Work)
- **Idle CPU Regression:** Idle host CPU on the base AOSP image (without GMS) MUST remain `< 1.0%` with `0` HLT exits. Even with GMS overlay attached, QivPlayer must not introduce hypervisor spin-polling.
- **Dirty Base Image or Legal Contamination:** Proprietary Google APKs MUST NEVER enter `system.erofs.img`, `vendor.erofs.img`, or the Git repository. A fresh instance without `--gms-overlay` (or an instance whose userdata is wiped when removing Play Store) MUST always boot pure GMS-free AOSP.
- **Clean-Room Violation:** Zero files, binaries, assets, or reverse-engineered logic may ever be copied from NetEase MuMu Player or any other commercial emulator.
- **Phase 1–5 Regressions:** All existing 79 CTests, strict `[phase5]` Digitalis ARM64 + Vulkan 1.3 + ASTC→BC7 + Quickstep Recents checks, `/W4 /WX`, and `clang-tidy` (0 warnings) must stay 100% green.

---

## 3. Hard Constraints

- **Licensing & SPDX:** Host C++23 (`PolyForm-Noncommercial-1.0.0`), guest kernel (`GPL-2.0-only`), dual-licensed ABI headers (`PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`), AOSP vendor HALs (`PolyForm-Noncommercial-1.0.0` or Apache-2.0 when adapting AOSP `minradio` under Apache-2.0). Zero proprietary GMS artifacts in Git.
- **Storage & Build Lab:** All AOSP volumes stay strictly on NVMe `J:\qiv-aosp\`. No SATA HDD `D:` writes.
- **Security:** ADB remains strictly `127.0.0.1:<instance_port>` (`ro.adb.secure=1`), `qiv_net` SSRF blocklist (`127.0.0.0/8`, `169.254.0.0/16`, `0.0.0.0/8`, gateway/DNS non-53) remains enforced unchanged beneath `virt_wifi`.
- **Bus Slot Budget:** `QIV_BUS_MAX_DEVICES == 16`. Current devices use 9 slots (`qiv_blk0..2`, `adb`, `asg`, `balloon`, `touch`, `audio`, `net`); optional `qiv_blk3` (`gms_overlay.ext4.img`) uses slot 10 with zero ABI breakage.

---

## 4. Approaches Considered

### 4.1 Google Play Store Provisioning (User Picked: Approach A + Genymotion-Style 1-Click Widget)
- **Approach A — Built-In 1-Click Widget Packing a Read-Only Local GMS Overlay from Official Google Android 16 SDK (`google_apis_playstore;x86_64`) *(Selected)***
  - **Mechanism:** User clicks `"Install Google Play Store"` in QivPlayer's GUI and accepts the liability/Android SDK license disclaimer. `qivplayer.exe` downloads Google's official `android-36` `google_apis_playstore;x86_64` package directly via WinHTTP (or uses a user-selected local GApps ZIP), runs a 3–5 s headless QivPlayer Linux 6.1 microVM worker to extract ONLY core Play Store + GMS Core + GSF + privapp permissions/sysconfig into `gms_overlay.ext4.img`, and attaches `gms_overlay.ext4.img` strictly read-only as `qiv_blk3` stacked over `/system/product` (and `/system/system_ext`) via read-only `overlayfs` at `on fs`.
  - **Pros:** Pure Windows 1-click UX (zero WSL/`sdkmanager` prerequisite for end-users), exact Android 16 (API 36) + native `x86_64` ABI match, 100% legal user-initiated fetch, base `system.erofs.img` stays untouched pure AOSP.
  - **Tradeoff:** One-time ~1.2 GB download from Google's public repository when the user opts in (temporary download deleted immediately after packing the ~250–350 MiB overlay).
- **Approach B — Third-Party GApps ZIP (MindTheGapps / NikGapps) Only *(Secondary Option inside Same Widget)***
  - **Tradeoff:** Android 16 third-party GApps packages target ARM64 primarily; `x86_64` builds are sparse and prone to API 36 privapp-permission mismatches. Supported as a manual `"Select local GApps ZIP..."` option in the same 1-click widget, while Google's official Android 16 `x86_64` SDK package is the reliable default.
- **Approach C — microG + Aurora Store *(Not Selected)***
  - **Tradeoff:** Lighter RAM, but lacks genuine Google Play Store and breaks Play Billing / games requiring authentic GMS Core.

### 4.2 Virtual Wi-Fi Implementation (Our Call: Linux `virt_wifi` + Cmdline SSID)
- **Option 1 — Linux `CONFIG_VIRT_WIFI` wrapping `qiv_net` (`buried_eth0` → `wlan0`) *(Selected)***
  - **Mechanism:** Patch `drivers/net/wireless/virt_wifi.c` (~15 lines) to add `module_param_string(ssid, ...)` (`virt_wifi.ssid=`). At boot, a lightweight `qiv_setup_wifi` helper renames `eth0` → `buried_eth0`, creates `wlan0` (`IFLA_INFO_KIND = "virt_wifi"`), brings `buried_eth0` up, and lets AOSP `WifiService` + `wpa_supplicant` auto-connect to the configured SSID.
  - **Pros:** Zero simulated 802.11 beacon timers (`0.0%` idle CPU), full `TRANSPORT_WIFI` + Wi-Fi icon + `Settings → Internet` SSID display, identical packet path through `qiv_net`.
- **Option 2 — `mac80211_hwsim` + `hostapd` Virtual AP *(Rejected)***
  - **Tradeoff:** Runs a full software 802.11 MAC + periodic 100 ms `hostapd` beacon daemon in guest userspace, violating QivPlayer's `<1.0%` idle CPU invariant and adding complex virtual radio routing.

### 4.3 Virtual SIM & Carrier Implementation (Our Call: AOSP 16 `minradio` AIDL HAL)
- **Option 1 — Adapted AOSP 16 `hardware/interfaces/radio/aidl/minradio` (`qiv-radio-service`) *(Selected)***
  - **Mechanism:** Build a thin vendor AIDL Radio service atop AOSP 16's `android.hardware.radio-library.minradio`, reading carrier/MCC/MNC/IMEI/phone-number properties from kernel cmdline (`androidboot.qiv_carrier=`, `androidboot.qiv_mcc_mnc=`, `androidboot.qiv_imei=`). Reports `SIM_STATE_READY`, registered LTE/5G voice+data state, and strong signal bars while marking cellular data disconnected/standby when Wi-Fi is active (so all traffic flows over `wlan0` with zero extra network plumbing).
  - **Pros:** Pure event-driven Binder (0% idle CPU), native Android 16 AIDL Radio v3/v4 interfaces, zero legacy AT-command modem socket daemon (`rild` + host modem emulator).
- **Option 2 — Legacy Cuttlefish `reference-ril` + Host AT-Command Modem Daemon *(Rejected)***
  - **Tradeoff:** Requires a host-side virtual serial/vsock AT-command emulator + guest `rild`, far more moving parts and legacy HIDL/AT state machines for zero extra user value.

### 4.4 Browser Choice (Our Call: AOSP `webview` + `Browser2`)
- **Selected:** Bundle AOSP 16's prebuilt **Chromium 141 System WebView** (`external/chromium-webview`) + **`Browser2`** (lightweight WebView-powered browser, ~2 MB APK). This gives users both a working preinstalled browser AND full Chromium 141 WebView support for every game login dialog without adding another ~250 MB standalone Chromium binary to `/system`. Users can also install full Chrome/Firefox from Play Store or `adb install`.

---

## 5. High-Level Architecture & Component Design

```text
Windows Host (qivplayer.exe)
├── InstanceManager (host/app/instance_manager.*)
│   ├── <instances-root>/<id>/instance.json   (name, profile, vCPUs, RAM, res, model, ssid, carrier, mcc_mnc, imei, mac, adb_port, gms_enabled)
│   └── <instances-root>/<id>/userdata.ext4.img (copied sparsely from staged template on create/clone)
│
├── Shared Read-Only Images (--android-dir)
│   ├── system.erofs.img       -> /dev/block/qiv_blk0  (pure AOSP 16 + WebView 141 + Browser2 + Gallery2 + Contacts + QivAppCloner)
│   ├── vendor.erofs.img       -> /dev/block/qiv_blk1  (HALs + qiv_setup_wifi + qiv-radio + Wi-Fi/Telephony permissions)
│   └── gms_overlay.ext4.img   -> /dev/block/qiv_blk3  (OPTIONAL user-provisioned Play Store + GMS Core + GSF read-only overlay)
│
├── Kernel Cmdline Identity Parameters (passed per instance)
│   ├── virt_wifi.ssid=Tenda_092f08c1f0ea    (randomized per instance from realistic router prefixes on create, persisted)
│   ├── androidboot.qiv_net_mode=wifi|eth    (default: wifi)
│   ├── androidboot.qiv_device_name=QivPlayer (user-facing Settings.Global.DEVICE_NAME & net.hostname; Build.MODEL fixed to "QivPlayer")
│   ├── androidboot.qiv_carrier=T-Mobile
│   ├── androidboot.qiv_mcc_mnc=310260
│   └── androidboot.qiv_imei=<15-digit Luhn-valid synthetic IMEI>
│
└── Guest Linux 6.1.193 + AOSP 16
    ├── Network: qiv_net (eth0) -> renamed buried_eth0 -> virt_wifi (wlan0) -> WifiService + wpa_supplicant -> DHCP via QivNetDevice
    ├── Telephony: qiv-radio-service (minradio AIDL) -> TeleService / SubscriptionManager -> SIMs: T-Mobile + LTE/5G bars
    ├── GMS Overlay (when qiv_blk3 present):
    │     on fs: mount ext4 ro /dev/block/qiv_blk3 /mnt/qiv_gms
    │            mount overlay ro lowerdir=/mnt/qiv_gms/product:/system/product /system/product
    │            (and /mnt/qiv_gms/system_ext:/system/system_ext if directory exists)
    └── App Cloner: QivAppCloner APK using Android 16 USER_TYPE_PROFILE_CLONE
```

### 5.1 Virtual Wi-Fi (`virt_wifi`) & Randomized Router SSID
- **Host SSID Generator:** When creating a new instance (or running default instance without a saved SSID), generate a persistent realistic home-router SSID from a curated list of common prefixes (`TP-Link_`, `TP-Link_5G_`, `Tenda_`, `ASUS_5G_`, `NETGEAR_`, `Linksys_`) plus 6–8 lowercase hex chars derived from CSPRNG, persisted in `instance.json` (and user-editable).
- **Linux Kernel Patch (`guest/kernel/patches/virt_wifi_ssid.patch` applied by `build_kernel.sh`):**
  - Enable `CONFIG_NETDEVICES=y`, `CONFIG_WLAN=y`, `CONFIG_CFG80211=y`, `CONFIG_VIRT_WIFI=y`, `CONFIG_WIRELESS=y` (no `MAC80211`, no physical Wi-Fi drivers, no `mac80211_hwsim`).
  - Replace hardcoded `"VirtWifi"` in `drivers/net/wireless/virt_wifi.c` with a `char virt_wifi_ssid[33] = "VirtWifi"` `module_param_string(ssid, ...)` validated to 1..32 printable ASCII bytes; also randomize or accept `virt_wifi.bssid=` (locally-administered unicast MAC) so the AP BSSID is realistic.
- **Guest Bring-Up:**
  - `qiv_setup_wifi` (small C++ vendor binary invoked in `init.qivplayer.rc` on `early-boot` when `ro.boot.qiv_net_mode != eth`): renames `eth0` → `buried_eth0`, creates `wlan0` (`virt_wifi`) over `buried_eth0`, sets `buried_eth0` UP.
  - Bundle AOSP `android.hardware.wifi.xml`, `wificond`, `wpa_supplicant` + minimal `wpa_supplicant.conf`, and `com.android.hardware.wifi` (or `virt_wifi`-compatible `IWifi` vendor HAL).
  - Auto-connect on boot: if no saved network matches `virt_wifi.ssid`, `init.qivplayer.rc` (after `sys.boot_completed=1` / `wifi` service up) runs `cmd wifi set-wifi-enabled enabled; cmd wifi connect-network "<ssid>" open` once, which persists in `WifiConfigStore.xml` for all subsequent boots.
  - `qiv_net` host NAT requires zero protocol changes (DHCP/ARP/DNS/TCP/UDP work identically through `virt_wifi` → `buried_eth0` → `qiv_net`!).
  - Keep `--net-mode ethernet` (passes `androidboot.qiv_net_mode=eth`) so existing Ethernet tests and headless users still have direct `eth0` mode if desired.

### 5.2 Virtual SIM & Carrier (`qiv-radio-service`)
- **Vendor Service:** Adapt AOSP 16's `hardware/interfaces/radio/aidl/minradio` (`minradio-example`) into `guest/android/hardware/qiv/radio/` (`android.hardware.radio-service.qiv`) implementing `IRadioConfig`, `IRadioModem`, `IRadioNetwork`, `IRadioSim`, and `IRadioData`.
- **Configurable Identity:** Read `ro.boot.qiv_carrier` (default `"T-Mobile"`), `ro.boot.qiv_mcc_mnc` (default `"310260"`), and `ro.boot.qiv_imei` (Luhn-valid synthetic 15-digit IMEI generated per instance and persisted in `instance.json`).
- **Behavior:**
  - `IRadioSim` reports 1 physical slot, `CARDSTATE_PRESENT`, `APPSTATE_READY`, synthetic IMSI/ICCID matching the configured MCC/MNC.
  - `IRadioNetwork` reports registered home network (`REG_STATE_HOME`), operator alpha-long = carrier name, numeric = MCC+MNC, LTE/NR RAT with strong RSSI/RSRP signal bars.
  - `IRadioData` reports no active cellular data call (or standby) while Wi-Fi is connected, keeping routing clean through `wlan0`.
  - Remove `ro.radio.noril=yes` from `qivplayer_x86_64.mk`; ship `android.hardware.telephony.gsm.xml`, `android.hardware.telephony.data.xml`, `android.hardware.telephony.subscription.xml`, `android.hardware.telephony.radio.access.xml`, and `TeleService` (still omitting Bluetooth, NFC, Camera, Print, GPS, Sensors).

### 5.3 Consumer Apps, WebView & Clean Device Naming
- **Branding (`qivplayer_x86_64.mk` + `init.qivplayer.rc`):**
  - `PRODUCT_MODEL := QivPlayer` (was `QivPlayer x86_64`), `PRODUCT_BRAND := QivPlayer`, `PRODUCT_MANUFACTURER := QivPlayer`.
  - **Design call (no fragile `system/core/init` patch):** `ro.product.model` / `Build.MODEL` is baked cleanly as `"QivPlayer"` in the shared read-only images (zero `x86_64` string), while per-instance friendly display naming (`androidboot.qiv_device_name`) sets `Settings.Global.DEVICE_NAME` and `net.hostname` at boot.
  - Verify `ro.product.model`, `ro.product.vendor.model`, Settings, and Files sidebar show **`QivPlayer`** with no `x86_64` string.
- **Preinstalled Open-Source Packages (`qivplayer_x86_64.mk`):**
  - `webview` (`external/chromium-webview`, Chromium 141 `x86_64`) + `config_webview_packages.xml` verification so `dumpsys webviewupdate` selects `com.android.webview` cleanly.
  - `Browser2` (default preinstalled Chromium WebView browser).
  - `Gallery2` (photo/screenshot viewer).
  - `Contacts` (contacts provider + app).
  - `QivAppCloner` (small custom AOSP app for in-guest cloning, Section 5.5).
- **Partition Size Check:** Increase `BOARD_SYSTEMIMAGE_PARTITION_SIZE` if needed (currently 2 GiB cap with ~650 MiB used; adding WebView 141 + Browser2 + Gallery2 + Contacts + TeleService + Wifi adds ~220–300 MiB EROFS, comfortably under 1.1 GiB!).

### 5.4 Built-In 1-Click Google Play Store Widget & Read-Only GMS Overlay (Approach A)
- **Host GUI Widget (`host/app/gms_installer.{hpp,cpp}` + `host/shell/imgui_overlay.*`):**
  - Exposed via an **`Install Play Store`** / **`Google Play`** action in the ImGui toolbar & Device Manager (and `--gms-overlay <path>` CLI override).
  - **Disclaimer & Consent Gate:** Displays a non-dismissible modal clearly explaining that Google Play Store and Google Play Services are proprietary Google software not shipped with QivPlayer, downloaded directly by the user under Google's Android SDK License (or loaded from a user-selected local GApps ZIP). No network request occurs until the user clicks **Accept & Install**.
  - **Pure-Windows Fetch & Pack (Zero WSL Prerequisite):**
    1. Fetches `https://dl.google.com/android/repository/sys-img/google_apis_playstore/sys-img2-3.xml` via WinHTTP, resolves the latest `android-36` `x86_64` archive URL and SHA-1 checksum, and streams the download to a temporary cache file with progress/cancel UI. (Alternatively, user selects a local GApps ZIP or pre-downloaded SDK image directory.)
    2. Unpacks the archive's `system.img` / `product.img` (or GApps ZIP payload) on Windows and spawns a 3–5 s headless QivPlayer Linux 6.1 microVM worker (`bzImage` + tiny BusyBox/initramfs flasher) with the source image attached read-only and a blank 512 MiB `gms_overlay.ext4.img` attached read-write.
    3. Inside the Linux 6.1 microVM, the flasher mounts the source read-only, formats `gms_overlay.ext4.img` (`mke2fs`), copies ONLY the minimal allowlist (`Phonesky`, `PrebuiltGmsCore`, `GoogleServicesFramework`, required shared libs/framework JARs, `privapp-permissions-google*.xml`, `sysconfig/google*.xml`, `default-permissions/*.xml`; explicitly excluding YouTube, Maps, Play Games, Chrome, Photos), preserves SELinux `security.selinux` labels, syncs/unmounts cleanly, and deletes the temporary SDK download.
- **Host Runtime Wiring (`host/app/android_profile.*`, `host/app/main.cpp`, `host/devices/device_set.*`):**
  - When an instance has `gms_enabled = true` (or `--gms-overlay <path>` is passed), attaches `gms_overlay.ext4.img` strictly **read-only** as the 4th `QivBlk` disk (`/dev/block/qiv_blk3`) and passes `androidboot.qiv_gms_overlay=1`.
- **Guest Boot Wiring (`init.qivplayer.rc`, `ueventd.qivplayer.rc`, `sepolicy/`):**
  - Add `/dev/block/qiv_blk3` (`0660 root system`, `system_block_device`).
  - During `on fs` (immediately after `mount_all --early` mounts `/system` and `/vendor`, BEFORE `post-fs-data` / `zygote` / `PackageManagerService`):
    - When `ro.boot.qiv_gms_overlay=1`, mount `/dev/block/qiv_blk3` read-only (`ext4 ro`) at `/mnt/qiv_gms`.
    - Stack read-only `overlayfs` onto `/system/product` (`ro,lowerdir=/mnt/qiv_gms/product:/system/product`) and, if `/mnt/qiv_gms/system_ext` exists, onto `/system/system_ext` (`ro,lowerdir=/mnt/qiv_gms/system_ext:/system/system_ext`).
- **Disable / Uninstall Semantics (Design Call — Clean & Safe):**
  - Once an instance boots with Play Store, GMS Core and Play Store self-update into writable `/data/app/` and write accounts into `userdata.ext4.img`. To prevent broken orphaned `/data/app` APKs or `packages.xml` corruption, disabling Play Store on an instance that has previously booted with GMS prompts the user to either **(a) wipe that instance's userdata** to return to pure GMS-free AOSP, or **(b) create a fresh GMS-free instance** while keeping the Play Store instance intact.
- **Local Verification:** On this workstation we will execute the 1-click installer flow against Google's official Android 16 `google_apis_playstore;x86_64` image, verify `com.android.vending` and `com.google.android.gms` load as privileged system apps and Play Store launches cleanly over HTTPS, and verify a clean instance without `gms_overlay.ext4.img` remains 100% pure GMS-free AOSP (never committing Google binaries or `gms_overlay.ext4.img` to Git).

### 5.5 Multi-Instance Manager & In-Guest App Cloner
- **Host Multi-Instance Manager (`host/app/instance_manager.{hpp,cpp}`):**
  - Default storage root: `<qiv-deps>/instances/` (or `--instances-dir <path>`).
  - **Template Protection & Bare `--android-dir` Semantics (Design Call):** `<android-dir>/userdata.ext4.img` is treated strictly as an immutable **clean template**. Invoking `qivplayer.exe --android-dir <dir>` without `--instance` automatically provisions/boots managed default instance `default` (`#0`) under `<instances-root>/default/` (persisting its randomized SSID, IMEI, MAC, and `instance.lock` cleanly), while low-level CI/automated tests can still pass an explicit `--userdata-img <path>` or direct `DeviceSet` config without touching managed instances.
  - Each instance directory `<id>/` contains:
    - `instance.json`: schema-validated JSON (`id`, `name`, `profile`, `vcpu_count`, `ram_mb`, `width`, `height`, `dpi`, `device_name`, `wifi_ssid`, `carrier_name`, `mcc_mnc`, `imei`, `mac_addr`, `adb_port` auto-assigned `5555, 5557, 5559, ...`, `gms_enabled`, `gms_ever_booted`, `net_mode`).
    - `userdata.ext4.img`: sparse copy of the staged template `userdata.ext4.img` (cloned on `--clone-instance`).
    - `instance.lock`: exclusive Win32 file lock held while running so two `qivplayer.exe` processes can never mount the same `userdata.ext4.img`.
  - **Display Resolution Scope (Design Call):** Guest HWC3 remains fixed at `1280×720 @ 60 Hz, 240 dpi` throughout Phase 6A (avoiding an unbudgeted HWC3 + InputMapper refactor). `width`, `height`, and `dpi` are stored in `instance.json` for schema forward-compatibility (controlling initial host window size in 6A; full guest HWC3 multi-resolution 540p/720p/1440p/4K + 120 Hz switching lands in Phase 6B).
  - CLI commands: `--list-instances`, `--create-instance <name>`, `--clone-instance <src> <dst>`, `--delete-instance <name>`, `--instance <name>`.
  - **Modern Fluent Dear ImGui Management Shell (`host/shell/imgui_overlay.{hpp,cpp}`, `host/shell/fluent_theme.{hpp,cpp}`):**
    - **Typography & Theme:** Load Windows' native `C:\Windows\Fonts\segoeui.ttf` (with clean fallback to built-in font if unavailable) + Fluent Light / Dark theme (`WindowRounding`, `FrameRounding`, card containers with 1 px borders, `#2563EB` primary accent) — zero Electron/Qt/WebView2 bloat, keeping Pre-D3D11 shell Private Working Set `< 20 MiB`.
    - **Dedicated 36 px Top Control Bar (Non-Overlapping):** Reserves a 36 px header strip above the Android canvas (updating `D3D11Compositor` & `InputMapper` viewport rect so host controls never cover Android's status bar or intercept guest taps!). Includes instance title, quick Android nav (`Back`, `Home`, `Apps`), `Aim (F1)`, `Vol`, **`Google Play`** 1-click widget button, **`Instances`** button, and a **`⋮` Tools dropdown** (`APK Installation` via native Win32 File Open Dialog → loopback `adb install`, `Screenshot` saving PNG directly from the active frame, `Device Settings`, `Telemetry HUD (F2)`, `Restart Device`).
    - **Device Manager View (`--manager` or opened from `Instances`):** Modern card-based launcher (`+ New`, `Batch`, search/filter) showing each instance card (`#0`, `#1`, `Android 16`, cores/RAM/res badges, Running/Powered Off state, `▶` Launch in New Window, `⋮` context menu: `Device Settings`, `Disk Cleanup`, `Rename`, `Copy / Clone`, `Delete`).
    - **Left-Sidebar Card-Row `Device Settings` Modal:**
      - **Performance:** Graphics renderer (`Auto` / `Vulkan` / `ANGLE D3D11`), CPU & RAM profile preset, Smart Memory Optimization toggle (wires directly to `QivBalloon` Auto-Reclaim).
      - **Display:** Host window size preset, VSync toggle, Telemetry HUD (`F2`) toggle.
      - **Sound:** Host WASAPI audio output enable/mute & volume.
      - **Disk:** `userdata.ext4.img` path/size + Disk Cleanup (triggers guest `fstrim` / cache trim).
      - **Network:** Wi-Fi (`virt_wifi`) vs Ethernet mode, Wi-Fi SSID input + **Randomize** button, Virtual SIM carrier preset (`T-Mobile`, `AT&T`, `Vodafone`, `Custom`) + MCC/MNC.
      - **Model:** Device display name (`Settings.Global.DEVICE_NAME` & hostname) + synthetic IMEI with **Randomize** button.
      - **Google Play:** Built-in Genymotion-style 1-click **Install Google Play Store** button (disclaimer modal, WinHTTP progress bar, local GApps ZIP picker, remove/wipe option).
      - **Shortcuts:** View/configure `F1` Aim Lock, `F2` Telemetry HUD, `F12` Screenshot, and Android nav shortcuts.
- **In-Guest App Cloner (`guest/android/packages/apps/QivAppCloner/`):**
  - Uses Android 16's native `USER_TYPE_PROFILE_CLONE` (`UserManager` / `pm create-user --profileOf 0 --user-type android.os.usertype.profile.CLONE` + `pm install-existing --user <clone_uid> <pkg>`).
  - Minimal native Android app (`QivAppCloner`) listed in Launcher showing installed third-party apps with a one-tap **Clone / Remove Clone** toggle, creating badged duplicate icons in Launcher3 cleanly (backed by `android.permission.MANAGE_USERS` / priv-app permissions in AOSP).

---

## 6. What Is Left to the Builder (Implementation Details)

- Exact Soong module dependencies and SELinux `.te` rules required for `qiv_setup_wifi`, `wpa_supplicant`, `qiv-radio-service` (`minradio`), `overlayfs` mount of `qiv_blk3`, and `QivAppCloner` priv-app permissions.
- Exact allowlist of files inside `gms_overlay.ext4.img` discovered by inspecting the real Android 16 `google_apis_playstore;x86_64` SDK image during local testing (ensuring zero missing shared framework JARs or privapp XML denials).
- Unit tests (`test_instance_manager.cpp`, `test_gms_installer.cpp`, `test_qiv_net` Wi-Fi/DHCP checks, `test_android_hal_logic.cpp` config/radio checks) and a new strict hardware gate (`[phase6a]` verifying `wlan0` + randomized SSID `TRANSPORT_WIFI` `VALIDATED`, `dumpsys telephony.registry` `SIM_STATE_READY` + carrier `T-Mobile`, `dumpsys webviewupdate` Chromium 141, `Browser2`/`Gallery2`/`Contacts` packages, `Build.MODEL == "QivPlayer"`, App Cloner clone profile creation, Multi-Instance `instance.lock` + unique ADB ports, `<1.0%` idle CPU on base image, plus local 1-click Play Store verification).

---

## 7. Verification Strategy

1. **Host & Linux CI:** Full `.\tools\ci-check.ps1` (`0` `/W4 /WX` warnings, `0` `clang-tidy` warnings, Linux hygiene/SPDX/ASan+UBSan, all CTests 100% green).
2. **Base AOSP 16 Hardware Gate (`[phase6a]`):**
   - `getprop ro.product.model` == `"QivPlayer"` (no `x86_64`).
   - `dumpsys wifi` & `dumpsys connectivity` show `TRANSPORT_WIFI`, `VALIDATED`, connected to the host-injected router SSID (`virt_wifi.ssid`), with live HTTP 204 over `wlan0`.
   - `dumpsys telephony.registry` / `getprop gsm.sim.operator.alpha` shows `SIM_STATE_READY` and `T-Mobile` (`310260`).
   - `dumpsys webviewupdate` shows valid Chromium 141 `com.android.webview`; `Browser2`, `Gallery2`, `Contacts`, and `QivAppCloner` installed and launchable without crashes.
   - Clone profile (`USER_TYPE_PROFILE_CLONE`) creates cleanly and installs an existing APK into the cloned user.
   - Multi-Instance manager creates/clones two instances with distinct `instance.json` (unique SSID, IMEI, MAC, ADB port) and enforces `instance.lock` exclusion.
   - Base image idle host CPU `< 1.0%`, `0` HLT exits, `0` CPU presentation readbacks, Quickstep Recents zero crashes.
3. **Local 1-Click Play Store Verification (Not in Git):**
   - Run the built-in 1-click Play Store installer flow locally against Google's official Android 16 `google_apis_playstore;x86_64` package → verify `gms_overlay.ext4.img` mounts cleanly read-only at `/mnt/qiv_gms`, `com.android.vending` and `com.google.android.gms` register as privileged system apps, Play Store opens to sign-in screen without crash loops, and a clean instance without `gms_overlay.ext4.img` remains 100% pure GMS-free AOSP.
