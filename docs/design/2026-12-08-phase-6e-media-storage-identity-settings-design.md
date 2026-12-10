# QivPlayer Phase 6E Design Specification: Media Playback, Expandable Sparse Storage, Clean Rotate/Reboot, Verified Device/GPU Identity & MuMu-Style Settings

> **Date:** 2026-12-08
> **Status:** Implemented & Verified (Phase 6E Complete on `main`)
> **Baseline:** Phase 6D complete on `main` (`97dbdc9`, 118/118 CTests, `androidboot.selinux=enforcing`, `Launcher3QuickStep`, persistent 256 MiB shader cache, full BISE ASTC, 3-tier scaling, Laptop/Desktop soak gates).

---

## 1. Intent & Why

Real-world testing with Google Play Store, Gmail, YouTube, YouTube Shorts, and Cromite surfaced four concrete runtime gaps plus consumer usability expectations modeled after MuMu Player 12:

1. **Native Android video playback fails (`YouTube` & `YouTube Shorts` show `"Video unavailable"` / stuck at `0:00`):**
   - `guest/android/hardware/qiv/gralloc/{allocator,mapper}.cpp` only implement RGBA/RGB565/BLOB single-plane layouts and omit `YCbCr_420_888` (`0x23`), `YV12` (`0x32315659`), and `YCrCb_420_SP` (`NV21`/`0x11`) multi-plane layouts (`PLANE_LAYOUTS`) and YUV420→RGBA8888 host ColorBuffer upload.
   - `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` omits `/vendor/etc/media_codecs.xml`, `media_codecs_google_c2_{audio,video}.xml`, and `media_codecs_performance_c2.xml`, starving Android `MediaCodecList` / ExoPlayer of registered Codec2 software video decoders (`c2.android.avc.decoder`, `c2.android.vp9.decoder`, `c2.android.av1.decoder`, `c2.android.hevc.decoder`, `c2.android.aac.decoder`, `c2.android.opus.decoder`).
2. **Cromite `"Aw, Snap!"` renderer crash on Landscape video at default 2 GB RAM:**
   - Default Desktop profile allocated only `2048 MiB` RAM while Play Services + Play Store + SystemUI + Launcher3QuickStep + 1080p video decoding exceed 2 GB, causing `lmkd` to kill Chromium's renderer tab (verified: increasing RAM in Portrait immediately enabled Cromite video playback).
   - Default RAM tiers must move up (`4 GB` Desktop default; `2/3 GB`, `4/6 GB`, `8–12 GB`, or Custom) with `ro.config.low_ram=false` whenever `ram_mb >= 3072`.
3. **Landscape → Portrait rotate / in-guest reboot hangs on `android` boot animation:**
   - Console logs (`zram0: detected capacity change ... to 0`, `apexd: Started. subcommand = --unmount-all`) show an in-guest reboot/shutdown stalls indefinitely because QivPlayer's WHPX VMM (`host/vmm/{vcpu,io_bus,vm}.cpp`) lacks x86 reset (`0x64` / `0xCF9`) and ACPI PM1a_CNT shutdown traps.
   - Abrupt `WM_CLOSE` + immediate child process spawn during `RotateDevice` / `RestartDevice` / `SaveSettingsAndRestart` can race on `instance.lock` / `userdata.ext4.img` handle release and leave stale `wm size` / `wm density` overrides in `/data/system/display_settings.xml`.
4. **Low storage space (`"Free up space to install"`) after installing 3 Play Store apps:**
   - `BOARD_USERDATAIMAGE_PARTITION_SIZE` is hardcoded to **2 GiB** (`2147483648`).
   - Switching to Windows NTFS sparse files (`FSCTL_SET_SPARSE`) with configurable `16 / 32 / 64 / 128 GB` (or Custom `4..256 GB`) storage plus **offline pre-mount `e2fsck -pf` + `resize2fs`** on boot lets new AND existing instances expand cleanly while consuming near-zero extra SSD bytes and preserving existing Gmail login and installed apps.
5. **MuMu-inspired Device Settings, Verified Device Models & Selectable GPU Models:**
   - Alongside the clean base **QivPlayer** model, users need verified, manufacturer-accurate popular Android models (Samsung, ASUS, Google, OnePlus, Xiaomi, Huawei, Nubia/RedMagic, Sony) with editable Brand/Model/Network Model/IMEI/Phone number, non-forced recommended RAM-ROM & GPU suggestions, selectable GPU models (`Adreno 830/750/740/640/530`, `Mali-G715`, `Immortalis-G720`, Custom), categorized Display presets (`Tablet` / `Phone` / `UltraWide` / `Custom`), and Performance settings (`Renderer`, `RAM+Storage+CPU presets`, `Shader Cache size`, `Force Discrete GPU`, `Smart Memory`).

---

## 2. Goals, Non-Goals & Anti-Goals

### Goals
- **Native Video Playback:** Play H.264, VP9, and AV1 video + audio natively via Android `MediaCodec` (`mediaswcodec`) -> `Gralloc5 YCbCr_420_888 / YV12 / NV21` -> host `ColorBuffer` with 0 CPU presentation readbacks and 0 `SELinux Enforcing` AVCs, unblocking YouTube, YouTube Shorts, and ExoPlayer apps.
- **Zero OOM Browser Video:** Smooth Cromite 1080p YouTube playback out of the box with upgraded default/preset RAM tiers (`4 GB` Desktop default, `low_ram=0` at `>= 3 GB`).
- **Bulletproof Rotate & Reboot:** Trap x86 `0x64` (`0xFE`) / `0xCF9` reset & ACPI PM1a poweroff in WHPX VMM; flush block storage cleanly; pass `--wait-pid <parent_pid>` to restarted child; clear stale `wm size/density` overrides when boot display geometry changes.
- **Non-Destructive Sparse Storage (`16 / 32 / 64 / 128 GB` + Custom):** NTFS sparse `userdata.ext4.img` logical grow (grow-only, never shrink) + offline `e2fsck -pf` + `resize2fs` in guest `init` before mounting `/data`, preserving all user data/accounts/apps.
- **Verified Device & GPU Identity (Option A):** Boot-time `ro.product.{brand,manufacturer,model,device,name}` via minimal `init` patch (`guest/android/patches/init/`), `ro.boot.qiv_msisdn` in `RadioSim`, and `ro.boot.qiv_gpu_{vendor,renderer}` in `libGLESv2_qiv.so` + `vulkan.qiv.so`, backed by a verified manufacturer-accurate catalog with non-forced RAM/ROM recommendations.
- **MuMu-Style Fluent Device Settings:** Reorganized Performance (RAM+Storage+CPU presets `2/3 GB + 16/32 GB`, `4/6 GB + 64 GB`, `8 GB + 64/128 GB`, Custom, Renderer, Shader Cache budget, Force Discrete GPU via `DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE`, Smart Memory), Display (Tablet / Phone / UltraWide / Custom presets + FPS cap), Sound, Network, Model (Brand/Model/Network Model/Edit dialog, non-forced RAM-ROM suggestions, IMEI + randomize, Phone Number, GPU Model), and Storage management.

### Non-Goals
- Full `ro.build.fingerprint` / Play Integrity / hardware attestation spoofing (explicitly excluded per Option A decision to preserve Play Store & Play Services stability).
- Hardware-accelerated host DXVA/NVDEC passthrough (`MediaCodec` Codec2 software decoding on host multi-core x86_64 AVX2 easily sustains 1080p60/1440p30; host HW video decode can be a future Phase 7 optimization).
- Shrinking an existing `userdata.ext4.img` (grow-only prevents filesystem corruption).

### Anti-Goals
- Never wipe or corrupt existing `userdata.ext4.img` when upgrading storage size or rotating display.
- Never force-override user-chosen RAM, Storage, or GPU when selecting a Device Model (recommendations must be strictly opt-in).
- Never weaken `androidboot.selinux=enforcing` (zero `permissive` domains, zero `u:r:shell:s0` hacks).
- Never regress hard invariants (`< 20 MiB` pre-D3D11 WS, `< 1.0%` idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `< 9 GiB` slab-pin hard block, `127.0.0.1` loopback ADB, pristine `stage/userdata.ext4.img`).

---

## 3. Approaches Considered

| Approach | Description | Trade-offs | Decision |
|---|---|---|---|
| **Option A: Clean Boot-Time Properties + Host-Free Identity (Selected)** | Pass sanitized `androidboot.qiv_{brand,manufacturer,model,device,msisdn,gpu_vendor,gpu_renderer}` from `InstanceConfig`; apply `ro.product.*` cleanly in early `init` (`property_initialize_ro_product_props` patch) while keeping our genuine AOSP 16 `ro.build.fingerprint`; override GL/Vulkan renderer strings in guest ICDs; expand sparse ext4 offline before `/data` mount; implement Gralloc5 YUV420→RGBA upload + AOSP `media_codecs_c2.xml`. | Zero root/Magisk/Zygisk dependencies; 100% `SELinux Enforcing`; keeps Google Play Store & Play Services completely stable; matches MuMu's Model & GPU selector cleanly. | **Selected by User** |
| **Option B: Full OEM `ro.build.fingerprint` Spoofing** | Additionally forge OEM `ro.build.fingerprint` / `ro.build.description` / security patch strings. | High risk of Play Services / Play Store verification breakage when fingerprint disagrees with AOSP 16 QPR2 system binaries. | Rejected |
| **Option C: Online `resize2fs` after `/data` mount** | Mount `/data` first and run `resize2fs` online. | Fails on existing 2 GiB ext4 images created without sufficient reserved `resize_inode` GDT blocks; offline `e2fsck -pf` + `resize2fs` before `mount_all --late` works unconditionally on every existing `userdata.ext4.img`. | Rejected (use offline pre-mount resize) |

---

## 4. Technical Architecture Summary

### 4.1 Media Playback Stack (Gralloc5 YUV420 + AOSP Codec2)
- **Gralloc5 Formats (`guest/android/hardware/qiv/gralloc/`):**
  - Support `PixelFormat::YCBCR_420_888` (`0x23` -> `DRM_FORMAT_YUV420` `'YU12'`), `PixelFormat::YV12` (`0x32315659` -> `DRM_FORMAT_YVU420` `'YV12'`), `PixelFormat::YCRCB_420_SP` (`0x11` -> `DRM_FORMAT_NV21` `'NV21'`), and `PixelFormat::IMPLEMENTATION_DEFINED` (`0x22` -> `RGBA_8888` unless video/SW-YUV usage flags set, in which case `YUV420`).
  - Always allocate a shadow `memfd` for YUV formats (`y_stride = align16(w)`, `uv_stride = align16(w / 2)` for planar `YU12`/`YV12`, `uv_stride = align16(w)` for semi-planar `NV21`; total `y_size + 2 * uv_size`, checked `<= 64 MiB`).
  - Return spec-compliant 3-plane `PlaneLayout` metadata (`Y`, `CB`, `CR` with `horizontalSubsampling=2`, `verticalSubsampling=2`, exact byte offsets & strides) in `build_plane_layouts()` so `AHardwareBuffer_lockPlanes()`, `GraphicBuffer::lockYCbCr()`, and `C2Soft*` decoders work cleanly.
  - Implement fast, bounds-checked **BT.709 / BT.601 YUV420 → RGBA8888** conversion inside `sync_shadow_to_host()` on `qiv_unlock()`, uploading converted RGBA to the host `ColorBuffer` via `rcUpdateColorBuffer` (zero host shader changes; `SurfaceTexture` / `EGLImage` / `SurfaceFlinger` display video frames natively!).
- **AOSP Codec2 Registration (`guest/android/device/qiv/qivplayer/`):**
  - Copy `media_codecs_google_c2.xml`, `media_codecs_google_c2_audio.xml`, `media_codecs_google_c2_video.xml`, `media_codecs_sw.xml`, and a tailored `media_codecs.xml` + `media_codecs_performance_c2.xml` into `/vendor/etc/`.
  - Verify `com.android.media.swcodec` (`mediaswcodec`) starts cleanly under `SELinux Enforcing`, with least-privilege SELinux rules allowing `mediaswcodec` to use `qiv-gralloc-allocator`, `mapper.qiv.so`, and `/dev/qiv_asg` (`0` AVCs).

### 4.2 Guest Reset/Shutdown VMM Traps & Reliable Rotate/Restart
- **WHPX VMM Reset/Poweroff (`host/vmm/{io_bus,acpi_tables,vcpu,vm}.{hpp,cpp}`):**
  - Add `VmExitReason` (`None`, `HostStopRequested`, `GuestReboot`, `GuestPowerOff`, `FatalError`).
  - Trap x86 keyboard controller reset (`port 0x64`, write `0xFE`), PCI reset control (`port 0xCF9`, write bits `0x04`/`0x06`/`0x0E`), and ACPI FADT PM1a_CNT (`port 0x604`, `SLP_EN` bit `13`) in `IoBus` -> cleanly set `exit_reason` and call `Vm::request_stop()`.
  - Handle `GuestReboot` in `main.cpp` by closing cleanly and setting `restart_on_exit = true` (relaunching the instance seamlessly instead of hanging on `android` boot animation!).
- **Bulletproof Rotate / Restart Handoff (`host/app/main.cpp`, `guest/android/device/qiv/qivplayer/qiv_boot_complete.sh`):**
  - Add `--wait-pid <pid>` CLI option to `qivplayer.exe`: on startup before opening `instance.lock` or `userdata.ext4.img`, wait up to 8 s (`WaitForSingleObject` on `OpenProcess(SYNCHRONIZE, FALSE, parent_pid)`) for the exiting parent process to finish releasing WHPX/DXGI/file locks.
  - Ensure `QivBlkDevice::stop()` flushes dirty writes via `FlushFileBuffers()` on writable disks before closing handles.
  - In `qiv_boot_complete.sh`, check a persisted `/data/misc/qiv_last_display` marker against `ro.boot.qiv_{width,height,dpi}` and execute `wm size reset` / `wm density reset` whenever host display geometry changed so Android never applies a stale cached portrait/landscape override.

### 4.3 Expandable NTFS Sparse Storage (`16 / 32 / 64 / 128 GB` + Custom)
- **Host Side (`host/app/instance_manager.{hpp,cpp}`, `host/devices/qiv_blk.cpp`):**
  - Add `uint32_t storage_gb = 32u;` (`[4..256]`, default `32 GB` Standard/High, `16 GB` Low) to `InstanceConfig` (persisted in `instance.json`; backward-compatible default `32 GB` for existing configs on upgrade — wait: for existing instances whose `instance.json` lacks `storage_gb`, default to `32 GB` so existing 2 GB instances automatically upgrade cleanly to 32 GB on next boot without wiping!).
  - Implement `ensure_userdata_sparse_size(path, target_bytes)`: marks `userdata.ext4.img` sparse via `FSCTL_SET_SPARSE`, queries current size via `GetFileSizeEx`, and if `target_bytes > current_bytes` extends it via `SetFilePointerEx` + `SetEndOfFile` (strictly grow-only; returns actual logical size and allocated NTFS disk size via `GetCompressedFileSizeW` for UI display).
  - Verify `QivBlkDevice` and guest `drivers/qiv/qiv_blk.c` handle 64-bit sector offsets (`> 4 GiB` / up to `256 GiB`) cleanly without 32-bit truncation.
- **Guest Side (`guest/android/device/qiv/qivplayer/`):**
  - Ship `e2fsck` and `resize2fs` in `/system/bin/` (verify inclusion in `qivplayer_x86_64.mk`).
  - Add a tiny least-privilege `qiv_resize_data` helper binary (`guest/android/hardware/qiv/storage/qiv_resize_data.cpp`, coredomain `qiv_resize_data` in `sepolicy_system_ext/private/qiv_resize_data.te`) invoked via `exec_start qiv-resize-data` in `init.qivplayer.system_ext.rc` on `on late-fs` **immediately before** `mount_all /vendor/etc/fstab.qivplayer --late`:
    - Reads block device byte size (`BLKGETSIZE64` on `/dev/block/qiv_blk2`) and ext4 superblock byte size (`s_blocks_count * (1024 << s_log_block_size)` at offset 1024).
    - If `dev_bytes > fs_bytes + 4 MiB`, runs `/system/bin/e2fsck -pf /dev/block/qiv_blk2` (accepting exit codes `0` or `1` = errors fixed) followed by `/system/bin/resize2fs -f /dev/block/qiv_blk2`.
    - No-op (`< 1 ms`) on normal boots when sizes already match! Zero data loss on existing instances!

### 4.4 Verified Device Model & GPU Identity Catalog (Option A)
- **New Pure Data Module (`host/app/device_presets.{hpp,cpp}`):**
  - Verified manufacturer-accurate catalog (`QivPlayer (Default)` + 13 verified OEM models: Samsung Galaxy S25 Ultra `SM-S938B`, Samsung Galaxy S24 Ultra `SM-S928B`, Samsung Galaxy Tab S9 Ultra `SM-X910`, ASUS ROG Phone 8 Pro `ASUS_AI2401`, Google Pixel 9 Pro XL, OnePlus 13 `PJZ110`, OnePlus 12 `CPH2581`, Xiaomi 14 Ultra `24030PN60G`, Huawei Mate X5 `ALT-AL10`, RedMagic 9 Pro `NX769J`, Sony Xperia 1 VI `XQ-EC54`, Samsung Galaxy A55 `SM-A556B`, Google Pixel 8a `Pixel 8a`).
  - Each `DeviceModelPreset` carries: `id`, `display_label`, `brand`, `manufacturer`, `model`, `device_code`, `default_gpu_preset_id`, `real_specs_summary` (e.g., `"12 GB / 256–512 GB · Adreno 750"`), and 2–3 non-forced `RecommendedTier` suggestions (`ram_mb`, `storage_gb`, `vcpus`, `label`) clamped safely for emulator use.
  - Verified `GpuModelPreset` catalog: `default` (Native QivPlayer), `adreno_830` (`Qualcomm` / `Adreno (TM) 830`), `adreno_750`, `adreno_740`, `adreno_640`, `adreno_530`, `mali_g715` (`ARM` / `Mali-G715`), `immortalis_g720` (`ARM` / `Immortalis-G720`), `xclipse_530` (`Samsung` / `Samsung Xclipse 530`), `maleoon_910` (`Huawei` / `Maleoon 910`), plus `custom`.
  - Sanitized boot cmdline tokens (`androidboot.qiv_brand=`, `androidboot.qiv_manufacturer=`, `androidboot.qiv_model=`, `androidboot.qiv_device=`, `androidboot.qiv_msisdn=`, `androidboot.qiv_gpu_vendor=`, `androidboot.qiv_gpu_renderer=`; spaces encoded safely via `_` or hex/percent-free token encoding decoded cleanly in guest!).
- **Guest Plumbing:**
  - `guest/android/patches/init/0001-qiv-product-props-from-boot.patch`: in `property_initialize_ro_product_props()`, if `ro.boot.qiv_{brand,manufacturer,model,device}` are present, set `ro.product.{brand,manufacturer,model,device}` (and `ro.product.marketname`) cleanly before partition defaults lock them.
  - `guest/android/hardware/qiv/gl/gles2_android.cpp`: if `ro.boot.qiv_gpu_vendor` / `ro.boot.qiv_gpu_renderer` are non-empty, return them from `glGetString(GL_VENDOR)` / `glGetString(GL_RENDERER)` (decoding `_` space-escape cleanly); otherwise keep native ANGLE/QivPlayer strings.
  - `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp`: if `ro.boot.qiv_gpu_renderer` is non-empty, copy it into `VkPhysicalDeviceProperties::deviceName` (and match `vendorID` for Qualcomm `0x5143`, ARM `0x13B5`, Samsung `0x144D`, Huawei `0x19E5`).
  - `guest/android/hardware/qiv/radio/qiv_radio_identity.hpp` + `impl/RadioSim.cpp`: read `ro.boot.qiv_msisdn` (validated `^[+0-9]{4,18}$`, fallback `"+15550100123"`).

### 4.5 MuMu-Style Fluent Device Settings & Discrete GPU Preference
- **DXGI Discrete GPU Selection (`host/shell/d3d11_swapchain.{hpp,cpp}`):**
  - Add `bool prefer_discrete_gpu = true;` parameter to `D3D11SwapChain::create()`. When `true`, enumerate adapters via `IDXGIFactory6::EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, ...)` (skipping software WARP) before calling `D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, ...)` with clean fallback to default adapter.
- **Shader Cache Cap (`host/gfx/shader_disk_cache.hpp`, `host/gfx/angle_backend.{hpp,cpp}`, `host/app/main.cpp`):**
  - Pass per-instance `shader_cache_max_mb` (`128 / 256 / 512 MiB`) into `ShaderDiskCache`.
- **Reorganized Fluent Device Settings (`host/shell/imgui_overlay.{hpp,cpp}`):**
  - **Performance Tab:**
    - `Graphics renderer` (`Auto`, `Vulkan mode`, `ANGLE D3D11`)
    - `Performance preset` (`Low: 2C / 2 GB / 16 GB`, `Low+: 2C / 3 GB / 32 GB`, `Medium: 4C / 4 GB / 64 GB`, `Medium+: 4C / 6 GB / 64 GB`, `High: 8C / 8 GB / 64 GB`, `Ultra: 8C / 8 GB / 128 GB`, `Custom`)
    - Independent `CPU Cores (1–16)`, `RAM (2/3/4/6/8/12/16 GB or Custom)`, `Storage (16/32/64/128 GB or Custom, grow-only with live sparse SSD size readout)`
    - `Shader Cache Budget` (`128 MiB` / `256 MiB` / `512 MiB`)
    - `Force discrete graphics card` toggle
    - `Smart memory optimization` toggle
  - **Display Tab:**
    - MuMu-style grouped Resolution dropdown (`Tablet`, `Phone`, `UltraWide`, `Custom`) + Auto-DPI toggle / manual DPI + Refresh/FPS limit (`60 / 90 / 120 / 144 Hz`)
  - **Sound & Network Tabs:** Existing clean controls + live Mute & carrier/SSID editing.
  - **Model Tab (MuMu-inspired):**
    - `Device model` dropdown (`QivPlayer (Default)` + 13 verified models + `Custom`) + Brand / Device Model / Network Model summary card + `Edit` modal for custom overrides.
    - **Optional Recommendation Banner** when a model is selected (shows real-world specs + clickable non-forced buttons like `Apply 4 GB / 64 GB`, `Apply 8 GB / 128 GB`, `Match GPU: Adreno 750`).
    - Editable `IMEI` + 1-click `Randomize` (Luhn valid).
    - Editable `Phone number` (virtual SIM MSISDN).
    - `GPU model` dropdown (`Default (Native)`, `Ultra: Adreno 830`, `High: Adreno 750`, `High: Adreno 740`, `Medium: Adreno 640`, `Low: Adreno 530`, `Mali-G715`, `Immortalis-G720`, `Custom` with editable Vendor/Renderer).

---

## 5. Verification Done Gate
1. `.\tools\ci-check.ps1`: **100% PASS** (Linux CI 5/5, RelWithDebInfo + ASan `/W4 /WX` 0 warnings, `clang-tidy` 0 warnings, all CTests PASS).
2. **Live Media Gate (`[phase6e][media][hw]`):** Under `SELinux Enforcing`, Android `MediaCodec` (`c2.android.avc.decoder` / `c2.android.vp9.decoder`) + `Gralloc5 YCbCr_420_888` decodes and presents non-black multi-color video frames to host `ColorBuffer` with `0` presentation readbacks and `0` `mediaswcodec` AVCs; Cromite 1080p web video plays without `"Aw, Snap!"` crash.
3. **Live Storage Growth Gate (`[phase6e][storage][hw]`):** Expanding a 2 GiB `userdata.ext4.img` with a pre-existing sentinel file to `16 GiB` (NTFS sparse) boots cleanly, `df -h /data` reports `>= 14G` total capacity, actual NTFS allocated size stays `< 2.5 GiB`, and the sentinel file SHA-256 is 100% preserved.
4. **Live Rotate & Guest Reboot Gate (`[phase6e][reboot][hw]`):** Triggering in-guest `reboot` cleanly exits the VMM with `VmExitReason::GuestReboot` in `< 5 s` (zero hang on `android` boot animation), and Landscape → Portrait rotate restarts cleanly to `Launcher3QuickStep` with exact Portrait `wm size`.
5. **Live Device & GPU Identity Gate (`[phase6e][identity][hw]`):** Booting with `Samsung Galaxy S24 Ultra (SM-S928B)` + `Adreno (TM) 750` + custom MSISDN verifies `ro.product.brand=samsung`, `ro.product.model=SM-S928B`, `glGetString(GL_RENDERER)` contains `Adreno (TM) 750`, Vulkan `deviceName` contains `Adreno (TM) 750`, and `QivPlayer` default still boots clean with zero OEM leaks.
6. Template `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img`: completely untouched.
