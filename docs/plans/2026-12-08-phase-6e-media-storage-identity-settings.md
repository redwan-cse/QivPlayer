# Phase 6E: Media Playback, Expandable Sparse Storage, Clean Rotate/Reboot, Verified Device/GPU Identity & MuMu-Style Settings Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Fix all four live Phase 6D user-reported bugs (native YouTube/Shorts MediaCodec video playback, Cromite Landscape video OOM, Landscape→Portrait rotate/reboot hang, and 2 GiB Play Store storage exhaustion) and ship MuMu-inspired Performance/Display/Model settings with verified manufacturer-accurate device presets, non-forced RAM/ROM recommendations, selectable GPU models, and discrete GPU preference.

**Architecture:** Option A (clean boot-time identity + zero root/Zygisk under `androidboot.selinux=enforcing`): add multi-plane `YCbCr_420_888`/`YV12`/`NV21` support + BT.709/BT.601 YUV→RGBA upload to Gralloc5 and ship AOSP Codec2 XMLs (`mediaswcodec`); add x86 `0x64`/`0xCF9`/ACPI reset & poweroff traps to the WHPX VMM plus `--wait-pid` restart handoff; grow NTFS sparse `userdata.ext4.img` (`16/32/64/128 GB` + custom) with offline pre-mount `e2fsck -pf` + `resize2fs`; apply verified `ro.product.*` / MSISDN / GL+Vulkan GPU identity cleanly via `androidboot.qiv_*` cmdline tokens and expose everything through a redesigned MuMu-style Fluent Device Settings modal.

**Tech Stack:** C++23 (`clang-cl` 19.1.5 + Ninja + CMake 3.31), Windows Hypervisor Platform (WHPX), Direct3D 11 / DXGI 1.6 (`IDXGIFactory6`), Dear ImGui, AOSP 16 QPR2 (Soong, AIDL Gralloc5/IMapper5, Codec2 `mediaswcodec`, SELinux Enforcing), Catch2 v3.

**Spec:** [2026-12-08-phase-6e-media-storage-identity-settings-design.md](../design/2026-12-08-phase-6e-media-storage-identity-settings-design.md)

## Global Constraints

- SPDX header (`// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0`, or `# SPDX-License-Identifier: ...` for scripts/mk) on line 1 of every new source file.
- LF line endings on all guest sources, `.rc`, `.mk`, `.te`, `.sh`, and Python files.
- Zero `/W4 /WX` warnings on both `clang-cl-relwithdebinfo` and `clang-cl-asan`; zero `clang-tidy` warnings; Linux CI 5/5 PASS.
- Preserve all hard invariants: `< 20 MiB` pre-D3D11 WS (`<= 110 MiB` D3D11+ImGui WS), `< 1.0%` settled idle CPU, `0` HLT exits, `0` presentation CPU readbacks, `< 9 GiB` slab-pin hard block, `127.0.0.1` loopback ADB with `ro.adb.secure=1`, `androidboot.selinux=enforcing` (zero `permissive` domains, zero `u:r:shell:s0` hacks), zero proprietary binaries in Git.
- Never mutate `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` in place; never shrink or wipe an existing user `userdata.ext4.img` when growing storage.
- Never force-override user-selected RAM, Storage, or GPU when changing Device Model (recommendations are strictly opt-in).
- Always build Windows host targets via `.\tools\build.ps1` (Windows PowerShell 5.1; use `;` and check `$LASTEXITCODE`, never `&&`/`||`).

## Review Focus

1. **Cmdline / Property Injection via Custom Device Model or GPU String:** Spaces, quotes, `=`, `;`, `\n`, or non-ASCII characters entered in Custom Brand/Model/GPU/Phone Number must be strictly encoded/sanitized so they can never inject arbitrary kernel parameters or break `init` parsing (pinned in Task 1 & Task 4 tests).
2. **Existing 2 GiB Userdata Growth Without Data Loss:** Growing a populated 2 GiB `userdata.ext4.img` to `16/32/64/128 GB` must preserve 100% of existing files/accounts, never shrink if `storage_gb` is set lower than current file size, and stay sparse on NTFS (`allocated_bytes << logical_bytes`) (pinned in Task 2 & Task 7 tests).
3. **Gralloc5 YUV420 Odd-Dimension / Truncated-Buffer / Malformed-Dataspace Safety:** Odd widths/heights (e.g., `854x480`, `1920x1080`, `1080x1920`), `YV12` vs `YCbCr_420_888` vs `NV21` plane order, and `lock_rect` bounds checks must never OOB-read or crash `mediaswcodec` (pinned in Task 5 tests).
4. **64-Bit Block Offsets Beyond 4 GiB in `QivBlkDevice` & `qiv_blk.c`:** Reading/writing sectors at offsets `> 4 GiB` (up to `256 GiB`) must not overflow 32-bit `uint32_t` byte counters or `LARGE_INTEGER` arithmetic (pinned in Task 2 tests).
5. **Parent-Child Restart Lock Race (`--wait-pid`) & Guest Reboot Loop Safety:** A hung or already-exited parent PID must not block child launch beyond timeout (`<= 8 s`), and a guest crash-reboot loop must not infinitely spawn runaway processes (pinned in Task 3 tests).
6. **Multi-GPU Fallback When `Force Discrete GPU` Runs on iGPU-Only Laptops:** `IDXGIFactory6::EnumAdapterByGpuPreference(HIGH_PERFORMANCE)` on a single-GPU / WARP-only / older DXGI host must fall back gracefully to the primary hardware adapter without failing swapchain creation (pinned in Task 6 tests).

---

### Task 1: Verified Device Model & GPU Identity Catalog + Extended `InstanceConfig`

**Files:**
- Create: `host/app/device_presets.hpp`
- Create: `host/app/device_presets.cpp`
- Modify: `host/app/CMakeLists.txt` (add `device_presets.cpp` to `qiv_app_core`)
- Modify: `host/app/instance_manager.hpp:25-97`
- Modify: `host/app/instance_manager.cpp` (JSON persistence, cmdline emission, storage/RAM/identity defaults)
- Modify: `host/app/android_profile.hpp` (raise Desktop default RAM to `4096 MiB`, max `8192 MiB`, `low_ram=0` at `>= 3072 MiB`)
- Modify: `host/shell/telemetry.cpp` (update Standard/High tier defaults: `4 GB / 32 GB` Standard, `4–6 GB / 64 GB` High, `2 GB / 16 GB` Low)
- Test: `host/tests/test_instance_manager.cpp`

**Interfaces:**
- Produces:
  - `struct qiv::app::RecommendedMemoryTier { const char* label; uint32_t vcpus; uint32_t ram_mb; uint32_t storage_gb; };`
  - `struct qiv::app::DeviceModelPreset { const char* id; const char* display_name; const char* brand; const char* manufacturer; const char* model; const char* device_code; const char* default_gpu_preset_id; const char* real_specs; std::array<RecommendedMemoryTier, 3> recommended_tiers; size_t recommended_tier_count; };`
  - `struct qiv::app::GpuModelPreset { const char* id; const char* display_name; const char* vendor; const char* renderer; uint32_t vulkan_vendor_id; };`
  - `std::span<const DeviceModelPreset> qiv::app::device_model_presets() noexcept;`
  - `const DeviceModelPreset* qiv::app::find_device_model_preset(std::string_view id) noexcept;`
  - `std::span<const GpuModelPreset> qiv::app::gpu_model_presets() noexcept;`
  - `const GpuModelPreset* qiv::app::find_gpu_model_preset(std::string_view id) noexcept;`
  - `std::optional<std::string> qiv::app::encode_boot_prop_value(std::string_view raw, size_t max_len = 48u);` (strictly encodes spaces as `~` or rejects control/injection chars; companion `decode_boot_prop_value` for tests/guest)
  - `bool qiv::app::is_valid_msisdn(std::string_view phone) noexcept;`
  - New `InstanceConfig` fields (all backward-compatible in `instance.json`): `uint32_t storage_gb = 32u;`, `uint32_t shader_cache_max_mb = 256u;`, `bool prefer_discrete_gpu = true;`, `std::string model_preset_id = "qivplayer";`, `std::string device_brand = "QivPlayer";`, `std::string device_manufacturer = "QivPlayer";`, `std::string device_model = "QivPlayer";`, `std::string device_code = "qivplayer";`, `std::string phone_number = "+15550100123";`, `std::string gpu_preset_id = "default";`, `std::string gpu_vendor;`, `std::string gpu_renderer;`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_instance_manager.cpp`**

Add test case `"[instance][presets]"` asserting:
- `device_model_presets()` includes `"qivplayer"` first plus all 13 verified OEM presets (`samsung_s25_ultra` -> `SM-S938B`/`samsung`/`pa3q`, `samsung_s24_ultra` -> `SM-S928B`/`samsung`/`e3q`, `samsung_tab_s9_ultra` -> `SM-X910`/`samsung`/`gts9uwifi`, `asus_rog_8_pro` -> `ASUS_AI2401`/`asus`, `pixel_9_pro_xl` -> `Pixel 9 Pro XL`/`google`/`Google`/`komodo`, `oneplus_13` -> `PJZ110`/`OnePlus`, `oneplus_12` -> `CPH2581`/`OnePlus`, `xiaomi_14_ultra` -> `24030PN60G`/`Xiaomi`, `huawei_mate_x5` -> `ALT-AL10`/`HUAWEI`, `redmagic_9_pro` -> `NX769J`/`nubia`/`ZTE`, `sony_xperia_1_vi` -> `XQ-EC54`/`Sony`, `samsung_a55` -> `SM-A556B`/`samsung`, `pixel_8a` -> `Pixel 8a`/`google`/`Google`/`akita`), every preset has a valid `find_gpu_model_preset(p.default_gpu_preset_id)` and `recommended_tier_count >= 1`.
- `encode_boot_prop_value("Adreno (TM) 750")` succeeds with zero whitespace/shell metacharacters (`;`, `=`, `"`, `` ` ``, `\n`) and `decode_boot_prop_value` round-trips identically; injection strings (`"foo=1 init=/bin/sh"`, `"bar\nbaz"`) are rejected (`std::nullopt`).
- `is_valid_msisdn` accepts `"+15550100123"` and `"01711000000"`, rejects `""`, `"abc"`, `"+1;rm"`.
- `InstanceManager` JSON round-trip preserves `storage_gb`, `shader_cache_max_mb`, `prefer_discrete_gpu`, `model_preset_id`, `device_brand`, `device_manufacturer`, `device_model`, `device_code`, `phone_number`, `gpu_preset_id`, `gpu_vendor`, `gpu_renderer`.
- `build_android_launch_plan` emits `androidboot.qiv_brand=`, `androidboot.qiv_manufacturer=`, `androidboot.qiv_model=`, `androidboot.qiv_device=`, `androidboot.qiv_msisdn=`, `androidboot.qiv_gpu_vendor=`, `androidboot.qiv_gpu_renderer=` when non-default, omits GPU overrides for `"default"`, and sets `androidboot.qiv_low_ram=0` whenever `ram_mb >= 3072u` (and `=1` when `< 3072u`).
- Loading a legacy Phase 6D `instance.json` without the new keys defaults cleanly (`storage_gb=32`, `model_preset_id="qivplayer"`, `gpu_preset_id="default"`, `prefer_discrete_gpu=true`).

- [ ] **Step 2: Run targeted build/test to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`device_presets.hpp` / new fields undefined).

- [ ] **Step 3: Implement `device_presets.{hpp,cpp}` and update `instance_manager.{hpp,cpp}`, `android_profile.hpp`, `telemetry.cpp`**

- Create `host/app/device_presets.hpp` and `host/app/device_presets.cpp` with SPDX header and exact verified device/GPU tables plus `encode_boot_prop_value` / `decode_boot_prop_value` (safe ASCII whitelist `[A-Za-z0-9._()+-]` with space encoded as `~` so kernel cmdline never splits tokens; reject `~` in raw input or escape cleanly).
- Update `host/app/instance_manager.{hpp,cpp}` JSON serialization/deserialization, cmdline generation (`ram_mb >= 3072u -> qiv_low_ram=0`), and `apply_hardware_defaults()` (`LowRamLaptop`: `2C / 2048 MB / 16 GB`; `StandardDesktop`: `4C / 4096 MB / 32 GB`; `HighEndDesktop`: `4C / 4096 MB / 64 GB`).
- Update `host/app/android_profile.hpp` Desktop default to `4096 MiB` initial / `8192 MiB` max (still clamped cleanly to `max_ram_mb >= ram_mb` in `build_android_launch_plan`).
- Update any existing `test_instance_manager.cpp` / `test_telemetry.cpp` expectations for the upgraded 4 GB Desktop default.

- [ ] **Step 4: Build & run unit tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instance],[telemetry]" }`
Expected: ALL PASS, 0 warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/device_presets.hpp host/app/device_presets.cpp host/app/CMakeLists.txt host/app/instance_manager.hpp host/app/instance_manager.cpp host/app/android_profile.hpp host/shell/telemetry.cpp host/tests/test_instance_manager.cpp host/tests/test_telemetry.cpp
git commit -m "feat(phase6e): add verified device/GPU identity catalog, upgraded RAM/storage defaults, and boot prop encoding"
```

---

### Task 2: Expandable NTFS Sparse Storage (`16 / 32 / 64 / 128 GB` + Custom) & 64-Bit Block Verification

**Files:**
- Modify: `host/app/instance_manager.hpp` (declare `ensure_userdata_sparse_size` & `query_userdata_storage_stats`)
- Modify: `host/app/instance_manager.cpp` (implement NTFS `FSCTL_SET_SPARSE` grow-only helper, sparse copy on instance creation/clone, and auto-grow on `build_android_launch_plan` / launch)
- Modify: `host/devices/qiv_blk.cpp` (verify & enforce 64-bit `uint64_t` sector/byte offset math up to `256 GiB`)
- Modify: `host/app/main.cpp` (call `ensure_userdata_sparse_size` before mounting `userdata.ext4.img` in `BootWorker`; expose logical & allocated sparse GB in Settings)
- Create: `guest/android/hardware/qiv/storage/Android.bp`
- Create: `guest/android/hardware/qiv/storage/qiv_resize_data.cpp`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` (include `qiv_resize_data`, `e2fsck`, `resize2fs`)
- Modify: `guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc` (run `exec_start qiv-resize-data` on `on late-fs` before `mount_all --late`)
- Create: `guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/qiv_resize_data.te`
- Modify: `guest/android/device/qiv/qivplayer/sepolicy_system_ext/private/file_contexts`
- Test: `host/tests/test_instance_manager.cpp`, `host/tests/test_qiv_blk.cpp`

**Interfaces:**
- Consumes: `InstanceConfig::storage_gb` (Task 1).
- Produces:
  - `struct qiv::app::StorageSizeInfo { uint64_t logical_bytes = 0; uint64_t allocated_bytes = 0; bool is_sparse = false; };`
  - `std::expected<StorageSizeInfo, std::string> qiv::app::ensure_userdata_sparse_size(const std::filesystem::path& img_path, uint32_t target_gb);`
  - `std::optional<StorageSizeInfo> qiv::app::query_userdata_storage_stats(const std::filesystem::path& img_path) noexcept;`
  - Guest binary `/system/system_ext/bin/qiv_resize_data` (parses ext4 superblock at offset 1024, compares against `BLKGETSIZE64` of `/dev/block/qiv_blk2`, runs `/system/bin/e2fsck -pf` + `/system/bin/resize2fs -f` only when device grew by `>= 4 MiB`, exits `0` without touching data if already sized).

- [ ] **Step 1: Write failing unit tests in `host/tests/test_instance_manager.cpp` & `host/tests/test_qiv_blk.cpp`**

Add tests asserting:
- `ensure_userdata_sparse_size(tmp_img, 16u)` grows a 1 MiB file containing a known header+payload sentinel to exact `16ULL * 1024^3` logical bytes, keeps `allocated_bytes < 4 MiB` on NTFS (`is_sparse == true`), and preserves the original payload byte-for-byte.
- Calling `ensure_userdata_sparse_size(tmp_img, 4u)` on an already-16 GiB file does NOT shrink or truncate it (grow-only invariant; logical size remains `16 GiB`).
- `QivBlkDevice` read/write test with a 6 GiB sparse temp file verifies reading and writing sectors at offset `5 GiB` (`> 4 GiB` 32-bit boundary) with exact round-trip integrity.

- [ ] **Step 2: Run build to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`ensure_userdata_sparse_size` undefined).

- [ ] **Step 3: Implement host sparse growth + 64-bit `QivBlkDevice` audit + guest `qiv_resize_data` & SELinux policy**

- Implement `ensure_userdata_sparse_size()` using Win32 `CreateFileW` + `DeviceIoControl(FSCTL_SET_SPARSE)` + `GetFileSizeEx` + `SetFilePointerEx`/`SetEndOfFile` + `GetCompressedFileSizeW`. Update `copy_userdata_file()` so cloned/created userdata files preserve NTFS sparseness cleanly (using `FSCTL_SET_SPARSE` + skipping zero-blocks or `CopyFileExW` + sparse flag so copying a 64 GiB sparse image doesn't materialize 64 GiB of zeros!).
- Audit `host/devices/qiv_blk.cpp` and `guest/kernel/drivers/qiv/qiv_blk.c` for any `uint32_t` overflow on `sector * 512ULL` (`> 4 GiB`); fix if found.
- Author `guest/android/hardware/qiv/storage/qiv_resize_data.cpp` + `Android.bp` + minimal `qiv_resize_data.te` (coredomain, `allow qiv_resize_data block_device:dir search;`, `qiv_blk` device `rw_file_perms` + `ioctl`, execute `fsck_exec` / `e2fsck` & `resize2fs`, zero `permissive`).
- Wire `ensure_userdata_sparse_size(userdata_path, launch_cfg.storage_gb)` in `host/app/main.cpp` right before opening `QivBlkDevice` (never touching `stage/userdata.ext4.img`).

- [ ] **Step 4: Build & run unit tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[instance],[blk]" }`
Expected: ALL PASS, 0 warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/app/instance_manager.hpp host/app/instance_manager.cpp host/devices/qiv_blk.cpp host/app/main.cpp guest/android/hardware/qiv/storage/ guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk guest/android/device/qiv/qivplayer/init.qivplayer.system_ext.rc guest/android/device/qiv/qivplayer/sepolicy_system_ext/ host/tests/test_instance_manager.cpp host/tests/test_qiv_blk.cpp
git commit -m "feat(phase6e): add grow-only NTFS sparse userdata (16-128 GB), 64-bit blk check, and offline pre-mount resize2fs"
```

---

### Task 3: WHPX Guest Reboot/Shutdown Traps & Reliable Rotate / Restart Handoff

**Files:**
- Modify: `host/vmm/io_bus.hpp` & `host/vmm/io_bus.cpp` (register x86 reset ports `0x64` / `0xCF9` and ACPI PM1a_CNT `0x604` callback)
- Modify: `host/vmm/acpi_tables.cpp` (advertise FADT `ResetReg = 0xCF9 / ResetValue = 0x06` + `PM1a_CNT_BLK = 0x604` so Linux `reboot()` / `poweroff()` hit our ports cleanly instead of looping!)
- Modify: `host/vmm/vm.hpp` & `host/vmm/vm.cpp` (expose `VmExitReason`: `None`, `HostStopRequested`, `GuestReboot`, `GuestPowerOff`, `FatalError`)
- Modify: `host/devices/qiv_blk.cpp` (call `FlushFileBuffers` on writable disk handles during `stop()`)
- Modify: `host/app/main.cpp` (add `--wait-pid <pid>` startup wait; react to `VmExitReason::GuestReboot` by setting `restart_on_exit = true` with loop guard `<= 2` rapid auto-restarts; handle `GuestPowerOff` cleanly; forward `--uncapped`/`--keymap` on restart)
- Modify: `guest/android/device/qiv/qivplayer/qiv_boot_complete.sh` (reset stale `wm size` / `wm density` overrides whenever `ro.boot.qiv_{width,height,dpi}` changed from `/data/misc/qiv_last_display`)
- Test: `host/tests/test_uart_and_acpi.cpp`, `host/tests/test_phase1_boot.cpp`

**Interfaces:**
- Produces:
  - `enum class qiv::vmm::VmExitReason : uint8_t { None = 0, HostStopRequested, GuestReboot, GuestPowerOff, FatalError };`
  - `VmExitReason qiv::vmm::Vm::exit_reason() const noexcept;`
  - CLI flag `--wait-pid <pid>` in `qivplayer.exe` (waits up to 8 s on parent PID via `OpenProcess(SYNCHRONIZE, ...)` + `WaitForSingleObject`, no-op if parent already exited).

- [ ] **Step 1: Write failing unit & VMM tests in `host/tests/test_uart_and_acpi.cpp`**

Add tests asserting:
- `IoBus` dispatch on write `0xFE` to port `0x64` invokes the registered reboot callback; write `0x06` or `0x0E` to port `0xCF9` invokes reboot callback; write `(1u << 13)` (`SLP_EN`) to port `0x604` invokes poweroff callback; unrelated writes (e.g. `0x02` to `0xCF9`) do NOT trigger reset.
- Built ACPI FADT table carries valid checksum, `RESET_REG_SUP` flag, `ResetReg` at I/O `0xCF9` with value `0x06`, and `PM1a_CNT_BLK = 0x604`.

- [ ] **Step 2: Run build to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`VmExitReason` / reset callbacks undefined).

- [ ] **Step 3: Implement VMM reset/poweroff traps, FADT fields, `FlushFileBuffers`, `--wait-pid`, and `qiv_boot_complete.sh` display-override sync**

- Wire `0x64` (`0xFE`), `0xCF9` (`(val & 0x04) != 0`), and `0x604` (`(val & 0x2000) != 0`) handlers in `Vm` -> set `exit_reason_` atomically (`compare_exchange_strong` from `None`) and call `request_stop()`.
- Update `acpi_tables.cpp` FADT with `RESET_REG_SUP`, `ResetReg = IO 0xCF9`, `ResetValue = 0x06`, `PM1a_CNT_BLK = 0x604`, and recompute checksum.
- In `host/devices/qiv_blk.cpp`, call `FlushFileBuffers(disk_handle_)` on writable disks during `stop()` before closing handle.
- In `host/app/main.cpp`:
  - Parse `--wait-pid <pid>` and wait up to 8 s for parent termination before acquiring `instance.lock`.
  - Pass `--wait-pid <GetCurrentProcessId()>` plus `--uncapped` / `--keymap` in `spawn_qivplayer_instance_process()`.
  - In main loop, check `vm->exit_reason()`: on `GuestReboot` (if `uptime >= 5s` to prevent infinite crash loops), set `restart_on_exit = true` and post `WM_CLOSE`; on `GuestPowerOff`, post `WM_CLOSE`.
- In `qiv_boot_complete.sh`, compare `"${W}x${H}@${DPI}"` against `/data/local/tmp/qiv_last_display` (or `/data/misc/qiv_last_display` with `qiv_boot_setup` permissions) and run `wm size reset` + `wm density reset` on mismatch so Landscape↔Portrait rotate never inherits a stale cached display override.

- [ ] **Step 4: Build & run unit + Phase 1 boot tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[acpi],[uart],[phase1][hw]" }`
Expected: ALL PASS, 0 warnings.

- [ ] **Step 5: Commit**

```powershell
git add host/vmm/io_bus.hpp host/vmm/io_bus.cpp host/vmm/acpi_tables.cpp host/vmm/vm.hpp host/vmm/vm.cpp host/devices/qiv_blk.cpp host/app/main.cpp guest/android/device/qiv/qivplayer/qiv_boot_complete.sh host/tests/test_uart_and_acpi.cpp
git commit -m "feat(phase6e): trap WHPX guest reboot/poweroff (0x64/0xCF9/PM1a), flush qiv_blk, and harden rotate restart handoff"
```

---

### Task 4: Guest Device Identity, Virtual SIM MSISDN & GL/Vulkan GPU Model Plumbing (Option A)

**Files:**
- Create: `guest/android/patches/init/0001-qiv-product-props-from-boot.patch`
- Modify: `tools/build_aosp16.sh` (idempotently apply `guest/android/patches/init/*.patch` before Soong build, mirroring `patches/adbd/` & `patches/digitalis/`)
- Modify: `guest/android/hardware/qiv/gl/gles2_android.cpp` (read `ro.boot.qiv_gpu_vendor` / `ro.boot.qiv_gpu_renderer`, decode `~` -> space, return from `glGetString(GL_VENDOR/GL_RENDERER)`)
- Modify: `guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp` (read `ro.boot.qiv_gpu_renderer` / `ro.boot.qiv_gpu_vendor`, override `VkPhysicalDeviceProperties::deviceName` & `vendorID`)
- Modify: `guest/android/hardware/qiv/radio/qiv_radio_identity.hpp` & `guest/android/hardware/qiv/radio/impl/RadioSim.cpp` (parse `ro.boot.qiv_msisdn` into `RadioIdentity::msisdn`, fallback `"+15550100123"`)
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/property.te` & `property_contexts` (allow HALs/apps read access to `ro.boot.qiv_gpu_*` / `ro.boot.qiv_msisdn` under `SELinux Enforcing`)
- Test: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Consumes: `androidboot.qiv_{brand,manufacturer,model,device,msisdn,gpu_vendor,gpu_renderer}` from Task 1.
- Produces:
  - `RadioIdentity::msisdn` populated via `parse_radio_identity(..., msisdn_raw)`.
  - Pure header helper `qiv::gfx::decode_qiv_boot_gpu_string(...)` / `qiv::gfx::infer_vulkan_vendor_id(...)` shared/tested in `test_android_hal_logic.cpp`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_android_hal_logic.cpp`**

Add tests asserting:
- `parse_radio_identity("T-Mobile", "310260", valid_imei, "+14155550199")` sets `id.msisdn == "+14155550199"`, while invalid input (`"bad;msisdn"`) falls back cleanly to `"+15550100123"`.
- Boot GPU string decoding (`"Adreno~(TM)~750"` -> `"Adreno (TM) 750"`, `"Qualcomm"` -> `vendorID = 0x5143`, `"ARM"` -> `0x13B5`, `"Samsung"` -> `0x144D`, `"Huawei"` -> `0x19E5`).
- Patch file `guest/android/patches/init/0001-qiv-product-props-from-boot.patch` exists and targets `property_initialize_ro_product_props`.

- [ ] **Step 2: Run build to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`msisdn` arg / helper missing).

- [ ] **Step 3: Author `init` patch, update `gles2_android.cpp`, `vulkan_qiv_icd.cpp`, `qiv_radio_identity.hpp`, `RadioSim.cpp`, `build_aosp16.sh`, and SELinux contexts**

- Author `guest/android/patches/init/0001-qiv-product-props-from-boot.patch` against `system/core/init/property_service.cpp` so `property_initialize_ro_product_props()` checks `ro.boot.qiv_{brand,manufacturer,model,device}` first (decoding `~` -> space for `model`/`manufacturer` like `Pixel~9~Pro~XL` -> `Pixel 9 Pro XL`) before falling back to `ro.product.${partition}.*` (`QivPlayer`), leaving `ro.build.fingerprint` untouched!
- Update `tools/build_aosp16.sh` to apply `guest/android/patches/init/*.patch` idempotently (check `git -C system/core apply --check` / reverse-check).
- Update `gles2_android.cpp` (`glGetString`), `vulkan_qiv_icd.cpp` (`vkGetPhysicalDeviceProperties`), `qiv_radio_identity.hpp`, and `RadioSim.cpp`.
- Verify `ro.boot.qiv_gpu_*` is readable by `appdomain` (via `system_public_prop` or `vendor_public_default_prop` / standard `exported_default_prop` in `property_contexts` — zero `neverallow` violations).

- [ ] **Step 4: Build & run unit tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal]" }`
Expected: ALL PASS, 0 warnings.

- [ ] **Step 5: Commit**

```powershell
git add guest/android/patches/init/ tools/build_aosp16.sh guest/android/hardware/qiv/gl/gles2_android.cpp guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp guest/android/hardware/qiv/radio/ guest/android/device/qiv/qivplayer/sepolicy/ host/tests/test_android_hal_logic.cpp
git commit -m "feat(phase6e): wire Option A boot-time ro.product identity, virtual SIM MSISDN, and GL/Vulkan GPU model strings"
```

---

### Task 5: Gralloc5 Multi-Plane YUV420 (`YCbCr_420_888` / `YV12` / `NV21`) & AOSP Codec2 (`mediaswcodec`) Media Playback

**Files:**
- Create: `guest/android/hardware/qiv/gralloc/qiv_yuv_convert.h` (pure C/C++ header: stride alignment, planar/semi-planar offset math, and BT.709/BT.601 YUV420 → RGBA8888 converter — directly unit-testable on Windows host!)
- Modify: `guest/android/hardware/qiv/gralloc/allocator.cpp` (accept `YCBCR_420_888`, `YV12`, `YCRCB_420_SP`, `IMPLEMENTATION_DEFINED`; always allocate YUV shadow `memfd` with exact multi-plane byte size; expose `isSupported` accurately)
- Modify: `guest/android/hardware/qiv/gralloc/mapper.cpp` (return accurate 3-plane `PLANE_LAYOUTS` metadata for `YU12`/`YV12`/`NV21`, handle `qiv_lock` / `qiv_unlock` + `sync_shadow_to_host()` calling `qiv_yuv420_to_rgba8888` respecting buffer `Dataspace`)
- Create: `guest/android/device/qiv/qivplayer/media_codecs.xml`
- Create: `guest/android/device/qiv/qivplayer/media_codecs_performance_c2.xml`
- Modify: `guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk` (copy `media_codecs.xml`, `media_codecs_google_c2*.xml`, `media_codecs_performance_c2.xml` to `/vendor/etc/` and ensure `com.android.media.swcodec` is built/staged)
- Modify: `guest/android/device/qiv/qivplayer/sepolicy/qiv_hal.te` (ensure `mediaswcodec` / `mediacodec` can access `qiv_asg_device`, `hal_graphics_allocator_default`, and `mapper.qiv.so` under `SELinux Enforcing`)
- Test: `host/tests/test_android_hal_logic.cpp`

**Interfaces:**
- Produces:
  - `qiv_yuv_layout` (`y_stride`, `uv_stride`, `y_offset`, `u_offset`, `v_offset`, `uv_pixel_stride`, `total_bytes`) via `qiv_compute_yuv420_layout(uint32_t drm_fmt, uint32_t w, uint32_t h)`.
  - `qiv_yuv420_to_rgba8888(uint32_t drm_fmt, uint32_t w, uint32_t h, const uint8_t* src, size_t src_len, uint8_t* dst_rgba, size_t dst_len, bool bt709, bool full_range)`.

- [ ] **Step 1: Write failing unit tests in `host/tests/test_android_hal_logic.cpp`**

Add tests asserting:
- `qiv_compute_yuv420_layout` on `YU12` (`YCbCr_420_888`), `YV12`, and `NV21` for both even (`1920x1080`, `1080x1920`) and odd (`854x480`, `17x13`) dimensions produces 16-byte aligned non-overlapping Y/U/V plane offsets within `total_bytes`.
- `qiv_yuv420_to_rgba8888` accurately converts known BT.709 & BT.601 color bars (pure white, black, red, green, blue) for all three formats (`YU12`, `YV12`, `NV21`) within `<= 2` LSB error per channel with `alpha == 255`.
- Truncated `src_len` or `dst_len` returns `false` without OOB read/write.

- [ ] **Step 2: Run build to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`qiv_yuv_convert.h` missing).

- [ ] **Step 3: Implement `qiv_yuv_convert.h`, update Gralloc5 `allocator.cpp` & `mapper.cpp`, add Codec2 XMLs & SELinux rules**

- Implement integer fixed-point BT.709 & BT.601 YUV420→RGBA8888 conversion in `qiv_yuv_convert.h` (pure C/C++, fast inner loop, clamped `[0..255]`, zero heap allocations).
- Update `allocator.cpp` and `mapper.cpp` so `YCBCR_420_888` (`0x23`), `YV12` (`0x32315659`), and `YCRCB_420_SP` (`0x11`) allocate a proper multi-plane shadow `memfd`, report accurate 3-plane `PlaneLayout` (`Y`, `CB`, `CR` with `horizontalSubsampling = 2`, `verticalSubsampling = 2`, `sampleIncrementInBits = 8` for planar / `16` for `NV21`), and convert+upload to the host `ColorBuffer` in `sync_shadow_to_host()` on `qiv_unlock()`.
- Create `/vendor/etc/media_codecs.xml` (including `media_codecs_google_c2_audio.xml`, `media_codecs_google_c2_video.xml`) and `/vendor/etc/media_codecs_performance_c2.xml` (realistic achievable frame rates for AVC/VP8/VP9/AV1/HEVC up to 1080p60/1440p30), wire into `qivplayer_x86_64.mk`, and add least-privilege `mediaswcodec` SELinux rules (zero `permissive`).

- [ ] **Step 4: Build & run unit tests**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors; if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[hal]" }`
Expected: ALL PASS, 0 warnings.

- [ ] **Step 5: Commit**

```powershell
git add guest/android/hardware/qiv/gralloc/ guest/android/device/qiv/qivplayer/media_codecs.xml guest/android/device/qiv/qivplayer/media_codecs_performance_c2.xml guest/android/device/qiv/qivplayer/qivplayer_x86_64.mk guest/android/device/qiv/qivplayer/sepolicy/ host/tests/test_android_hal_logic.cpp
git commit -m "feat(phase6e): add Gralloc5 YUV420 multi-plane support and AOSP Codec2 media_codecs for native video playback"
```

---

### Task 6: MuMu-Style Fluent Device Settings UI, Categorized Display Presets, Model/GPU Controls & Force Discrete GPU

**Files:**
- Modify: `host/shell/d3d11_swapchain.hpp` & `host/shell/d3d11_swapchain.cpp` (`prefer_discrete_gpu` via `IDXGIFactory6::EnumAdapterByGpuPreference(DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE)` with clean fallback)
- Modify: `host/gfx/angle_backend.hpp` & `host/gfx/angle_backend.cpp` (pass configurable `shader_cache_max_bytes` into `ShaderDiskCache`)
- Modify: `host/shell/imgui_overlay.hpp` & `host/shell/imgui_overlay.cpp`:
  - Extend `HudSettingsDraft` & `HudInstanceCard` with `storage_gb`, `storage_allocated_mb`, `shader_cache_max_mb`, `prefer_discrete_gpu`, `model_preset_id`, `device_brand`, `device_manufacturer`, `device_model`, `device_code`, `phone_number`, `gpu_preset_id`, `gpu_vendor`, `gpu_renderer`.
  - **Performance Tab:** Renderer (`Auto` / `Vulkan` / `ANGLE`), Performance Preset dropdown (`Low: 2C / 2 GB / 16 GB`, `Low+: 2C / 3 GB / 32 GB`, `Medium: 4C / 4 GB / 64 GB`, `Medium+: 4C / 6 GB / 64 GB`, `High: 8C / 8 GB / 64 GB`, `Ultra: 8C / 8 GB / 128 GB`, `Custom`), independent CPU / RAM / Storage (grow-only with live sparse SSD readout), Shader Cache Cap (`128 / 256 / 512 MiB`), `Force discrete graphics card` toggle, `Smart memory optimization` toggle.
  - **Display Tab:** MuMu-style categorized Resolution selector (`Tablet`: `2560x1440`, `1920x1080`, `1600x900`, `1280x720`; `Phone`: `1440x2560`, `1080x1920`, `900x1600`, `720x1280`; `UltraWide`: `3440x1440`, `2560x1080`, `1920x864`, `1680x720`; `Custom`), Auto-DPI + manual DPI, FPS limit (`60 / 90 / 120 / 144 Hz`).
  - **Model Tab:** `Device model` dropdown (`QivPlayer (Default)` + 13 verified OEM presets + `Custom`), `Brand` / `Device model` / `Network access model` card + `Edit` popup modal, non-forced **Recommended RAM/ROM & GPU** 1-click suggestion chips (never silently overwriting user choices!), editable `IMEI` + `Randomize` button, editable `Phone number`, `GPU model` dropdown (`Default (Native)`, `Ultra: Adreno 830`, `High: Adreno 750`, `High: Adreno 740`, `Medium: Adreno 640`, `Low: Adreno 530`, `Mali-G715`, `Immortalis-G720`, `Custom` with Vendor/Renderer inputs).
- Modify: `host/app/main.cpp` (wire `prefer_discrete_gpu` into `D3D11SwapChain::create()`, `shader_cache_max_mb` into `AngleBackend::create()`, and full `SaveSettings` / `SaveSettingsAndRestart` persistence & validation for all new `HudSettingsDraft` fields)
- Test: `host/tests/test_fluent_shell.cpp`, `host/tests/test_swapchain.cpp`

**Interfaces:**
- Consumes: `device_model_presets()`, `gpu_model_presets()`, `query_userdata_storage_stats()` (Tasks 1–2).
- Produces: Complete MuMu-inspired Fluent Device Settings UI and `D3D11SwapChain::create(..., prefer_discrete_gpu)`.

- [ ] **Step 1: Write failing tests in `host/tests/test_fluent_shell.cpp` & `host/tests/test_swapchain.cpp`**

Add tests asserting:
- Categorized display preset table contains all 12 MuMu-style presets (`Tablet`, `Phone`, `UltraWide`) with valid `(width, height, dpi)` and `Custom` fallback.
- Performance preset table covers `2 GB / 16 GB`, `3 GB / 32 GB`, `4 GB / 64 GB`, `6 GB / 64 GB`, `8 GB / 64 GB`, `8 GB / 128 GB`.
- Selecting a Device Model preset updates only `brand/manufacturer/model/device_code` and NEVER mutates `draft.ram_mb`, `draft.storage_gb`, or `draft.gpu_preset_id` unless the user explicitly invokes the recommendation apply helper.
- `D3D11SwapChain::create(hwnd, 640, 480, false, true)` (`prefer_discrete_gpu = true`) and `create(..., false)` both succeed cleanly and populate `adapter_info()`.

- [ ] **Step 2: Run build to verify RED failure**

Run: `.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors`
Expected: FAIL (`prefer_discrete_gpu` / new preset helpers undefined).

- [ ] **Step 3: Implement `D3D11SwapChain` discrete GPU preference, configurable `ShaderDiskCache` cap, MuMu-style Settings tabs, and `main.cpp` wiring**

- Update `D3D11SwapChain::create()` to query `IDXGIFactory6` (`CreateDXGIFactory2`), call `EnumAdapterByGpuPreference(idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, ...)` skipping `DXGI_ADAPTER_FLAG_SOFTWARE`, and fall back cleanly to `D3D_DRIVER_TYPE_HARDWARE` on older DXGI or single-adapter hosts.
- Pass `shader_cache_max_bytes` into `AngleBackend::create()` -> `ShaderDiskCache`.
- Implement clean, DPI-scaled, responsive MuMu-style Performance, Display, and Model tabs in `host/shell/imgui_overlay.cpp` (preserving `420..3840 px` responsiveness, `100%..250%` DPI scaling, and `< 20 MiB` pre-D3D11 WS).
- Wire all fields in `host/app/main.cpp` (`sync_settings_draft_from_card`, `SaveSettings`, `SaveSettingsAndRestart`, validation via `encode_boot_prop_value` / `is_valid_luhn_imei` / `is_valid_msisdn`).

- [ ] **Step 4: Build & run unit tests + shell benchmark**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo -WarningsAsErrors
if ($LASTEXITCODE -eq 0) { .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[shell],[instance],[swapchain]" }
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 60 --uncapped
```
Expected: ALL PASS, `pre_d3d11_ws_mb < 20.0`, `d3d11_imgui_ws_mb <= 110.0`, `interop_ok=true`.

- [ ] **Step 5: Commit**

```powershell
git add host/shell/d3d11_swapchain.hpp host/shell/d3d11_swapchain.cpp host/gfx/angle_backend.hpp host/gfx/angle_backend.cpp host/shell/imgui_overlay.hpp host/shell/imgui_overlay.cpp host/app/main.cpp host/tests/test_fluent_shell.cpp host/tests/test_swapchain.cpp
git commit -m "feat(phase6e): add MuMu-style Performance/Display/Model settings, non-forced recommendations, and discrete GPU preference"
```

---

### Task 7: Rebuild AOSP 16 Images, Run Live Phase 6E Verification Gates (Media, Storage, Reboot/Rotate, Identity) & Full CI

**Files:**
- Create: `host/tests/test_phase6e_consumer_polish.cpp`
- Modify: `host/tests/CMakeLists.txt` (register `test_phase6e_consumer_polish.cpp`)
- Modify: `README.md` (add Phase 6E Completed row, verified metrics, and documentation links)

**Interfaces:**
- Consumes: rebuilt staged AOSP 16 images (`system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`), `qiv_resize_data`, `media_codecs.xml`, Gralloc5 YUV420, `0001-qiv-product-props-from-boot.patch`, and WHPX reset traps from Tasks 1–6.
- Produces: Automated live WHPX Catch2 verification gates (`[phase6e][hw]`) proving all four bug fixes + Option A identity under `SELinux Enforcing`.

- [ ] **Step 1: Rebuild & stage AOSP 16 (`system.erofs.img`, `vendor.erofs.img`, `android-ramdisk.cpio.gz`)**

Run `tools/build_aosp16.sh` in WSL2 Docker (confirming `0001-qiv-product-props-from-boot.patch` applies cleanly, `sepolicy_neverallows` passes with 0 errors, `qiv_resize_data` + `media_codecs.xml` + Gralloc5 YUV420 + GL/Vulkan/Radio HALs build cleanly, and `J:\DevDrive\qiv-deps\stage\aosp16\userdata.ext4.img` stays untouched!).

- [ ] **Step 2: Author live WHPX verification gates in `host/tests/test_phase6e_consumer_polish.cpp`**

Register 4 focused `[phase6e][hw]` test cases (skipping gracefully if staged images absent):
1. **`[phase6e][media][hw]`:** Boots 4 GB Desktop instance (`SELinux Enforcing`), verifies `mediaswcodec` is running with `0` AVCs, `dumpsys media.player` / `MediaCodecList` lists `c2.android.avc.decoder`, `c2.android.vp9.decoder`, `c2.android.av1.decoder`, and `c2.android.aac.decoder`, exercises Gralloc5 `YCbCr_420_888` decode/present (plus Cromite HTML5 `<video>` / YouTube-compatible H.264/VP9 data-URI/WebM playback without `"Aw, Snap!"` crash), `0` presentation readbacks, `< 1.0%` idle CPU.
2. **`[phase6e][storage][hw]`:** Clones pristine 2 GiB template `userdata.ext4.img` to a temp instance, boots once to drop a known sentinel file (`/data/local/tmp/qiv_grow_sentinel.txt`), stops cleanly, grows the sparse image to `16 GiB` via `ensure_userdata_sparse_size(..., 16u)`, reboots, and verifies `df -k /data` reports `>= 14,000,000 KiB` total, sentinel file contents match 100%, `allocated_bytes < 3 GiB`, and `0` `qiv_resize_data` AVCs.
3. **`[phase6e][reboot][hw]`:** Boots an instance, runs `adb shell su 0 reboot`, verifies `vm->join()` exits cleanly within `<= 10 s` with `vm->exit_reason() == VmExitReason::GuestReboot` (zero freeze at `apexd --unmount-all`!), then rotates Landscape `1920x1080` → Portrait `1080x1920`, reboots cleanly, and verifies `wm size` == `1080x1920` and `Launcher3QuickStep` renders cleanly.
4. **`[phase6e][identity][hw]`:** Boots an instance configured as `Samsung Galaxy S24 Ultra (SM-S928B)` + `Adreno (TM) 750` + `+14155550199` and verifies `ro.product.brand == samsung`, `ro.product.manufacturer == samsung`, `ro.product.model == SM-S928B`, `ro.product.device == e3q`, `ro.boot.qiv_gpu_renderer == Adreno~(TM)~750`, Vulkan/GLES renderer string contains `Adreno (TM) 750`, `getenforce == Enforcing`, and `0` QivPlayer AVCs.

- [ ] **Step 3: Run full Phase 6E live gates + full `.\tools\ci-check.ps1` + `--benchmark-frames 60 --uncapped`**

Run:
```powershell
.\tools\ci-check.ps1
.\build\clang-cl-relwithdebinfo\host\app\qivplayer.exe --benchmark-frames 60 --uncapped
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = "1"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6b][hw]"
.\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe "[phase6e][hw]"
```
Expected:
- `.\tools\ci-check.ps1`: **ALL LOCAL CHECKS PASSED** (Linux CI 5/5, RelWithDebInfo + ASan `/W4 /WX` 0 warnings, `clang-tidy` 0 warnings, 100% CTests PASS).
- Shell benchmark: `pre_d3d11_ws_mb < 20.0`, `d3d11_imgui_ws_mb <= 110.0`, `interop_ok=true`.
- `[phase6b][hw]` & `[phase6e][hw]`: **ALL PASS** under `SELinux Enforcing`; `stage/userdata.ext4.img` untouched.

- [ ] **Step 4: Update `README.md` & Commit**

```powershell
git add host/tests/test_phase6e_consumer_polish.cpp host/tests/CMakeLists.txt README.md
git commit -m "feat(phase6e): add live media, sparse storage, reboot/rotate, and identity verification gates and update README"
```

---

## Self-Review Checklist
- **Spec coverage:** Every item in Section 1–5 of the Phase 6E Design Spec maps cleanly to Tasks 1–7 (Verified Device/GPU catalog + upgraded RAM/storage defaults -> Task 1; NTFS sparse 16–128 GB grow + 64-bit `qiv_blk` + offline `resize2fs` -> Task 2; WHPX `0x64`/`0xCF9`/ACPI PM1a reboot/shutdown traps + `--wait-pid` + `wm size reset` -> Task 3; Option A `ro.product.*` init patch + MSISDN + GL/Vulkan GPU strings -> Task 4; Gralloc5 YUV420 multi-plane + Codec2 `media_codecs.xml` -> Task 5; MuMu-style Performance/Display/Model settings + non-forced suggestions + Force Discrete GPU -> Task 6; AOSP rebuild + live `[phase6e][hw]` gates + full CI -> Task 7).
- **Type consistency:** `DeviceModelPreset`, `GpuModelPreset`, `RecommendedMemoryTier`, `StorageSizeInfo`, `ensure_userdata_sparse_size`, `VmExitReason`, `qiv_compute_yuv420_layout`, and `qiv_yuv420_to_rgba8888` share identical names across `Interfaces` and consuming tasks.
- **Review Focus coverage:** All 6 Review Focus items are pinned by explicit tests in Tasks 1, 2, 3, 4, 5, 6, and 7.
