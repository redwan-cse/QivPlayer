<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.6A Audit & Verification Evidence: Sandboxed GPU Worker, Per-UID `VkDevice`, Vulkan 1.3, Real `sync_file` Fences, AIDL `IMemtrack` & `qiv_blk` TRIM

**Date:** 2026-12-30
**Branch:** `feat/phase-7b6a-gpu-worker-vk13`
**Candidate Stage:** `..\qiv-deps\stage\aosp16-7b6a` (`qivplayer_x86_64-bp4a-userdebug`, Linux `6.1.193`, AOSP 16 `BP4A.251205.006`)
**Default Renderer Policy (`D2`):** ANGLE D3D11 remains the default (`kDefaultAutoSelectsVulkan = false`); Vulkan 1.3 (`sku_vk13`) is opt-in until Phase `7B.6B` completes OpenGL ES 3.1/3.2, cross-vendor ANGLE Vulkan routing, and `SkiaVK` HWUI evaluation.

---

## 1. Delivered Architecture & Security Boundaries

1. **Sandboxed Out-of-Process GPU Worker (`qiv_gpu_worker.exe`, `FOLLOW-UPS.md` #1, #13, #14, #21):**
   - `AsgAperture` (`host/vmm/asg_aperture.*`) backs each 4 MiB guest ASG slot with an anonymous Win32 pagefile section mapped via `VirtualAlloc2` + `MapViewOfFile3` inside the 512 MiB contiguous guest GPA aperture. Only a single slot's section handle and wake event are duplicated into `qiv_gpu_worker.exe` per `OpenCtxReq`; `qiv_gpu_worker.exe` never holds WHPX partition handles, guest RAM mappings, disk handles, or network sockets.
   - `launch_sandboxed_gpu_worker` (`host/gpu_worker/gpu_sandbox.cpp`) launches `qiv_gpu_worker.exe` with `CreateRestrictedToken(DISABLE_MAX_PRIVILEGE)`, **Low Mandatory Integrity Level (`S-1-16-4096` / `0x1000`)** with `NO_WRITE_UP`, `bInheritHandles = FALSE` (zero accidental handle inheritance), and a Win32 Job Object (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, `ActiveProcessLimit = 1`, UI restrictions blocking clipboard/desktop/exit-windows).
   - Private Named Pipe IPC (`host/gpu_worker/gpu_worker_ipc.*`) uses a `BCryptGenRandom` 64-bit nonce, owner-only DACL + Low-IL SACL, `PIPE_REJECT_REMOTE_CLIENTS`, fail-closed `4 KiB` control / `34 MiB` blob frame caps, and `fuzz_gpu_worker_ipc` (`20,000` ASan/UBSan libFuzzer runs, `0` crashes/leaks/UB).
   - Triple-buffered read-only DXGI NT handle hand-off (`DxgiFrameReceiver`, `host/gpu_worker/dxgi_frame_receiver.*`) transfers presentation textures from `qiv_gpu_worker.exe` to the UI compositor with `0` CPU readbacks and monotonic `surface_gen` validation.
   - `MfD3D11VideoBackend` stays in `qivplayer.exe` and imports/exports NV12 DXGI NT handles across the process boundary via `IVideoColorBufferImporter` (`CopyVideoToCbReq` / `CopyCbToVideoReq` / `EvictVideoHandle`).
   - **Live Crash Recovery Without VM Reboot:** `GpuWorkerSupervisor` (`host/gpu_worker/gpu_worker_supervisor.*`) catches unexpected `qiv_gpu_worker.exe` exit, blocks new context creation (`EAGAIN`), fails all active ASG slots (`QIV_ASG_CTX_STATE_ERROR` / `EPIPE`) and bumps `sync_reset_epoch`, respawns a fresh Low-IL worker (with a 3-in-60 s circuit breaker -> ANGLE-only fallback -> halted banner), and re-enables creates. Guest `QivGuestRingIOStream` unwinds immediately on `QIV_ASG_CTX_STATE_ERROR`, and `composer3-service.qiv` runs a `0.0%`-CPU `QIV_ASG_IOCTL_WAIT_RESET` watcher thread that exits cleanly on epoch advance so Android `init` (`onrestart restart surfaceflinger`) rebinds the display stack cleanly onto the new GPU worker without rebooting the Linux VM.
   - **Exception-Safe Teardown (`FOLLOW-UPS.md` #18):** `VmBeforeDeviceSetGuard` (`host/devices/device_set.hpp`) wired into `main.cpp`, `gms_installer.cpp`, and `headless_runner.cpp` guarantees `Vm::request_stop()` + `Vm::join()` always complete before `DeviceSet::stop()` and `GpuWorkerSupervisor::shutdown()` even on exception unwind.
   - **Bounded Reply Flush (`FOLLOW-UPS.md` #21):** `QivHostRingIOStream::writeFully()` bounds backpressure waits (`max_wait_ms = 2000`) and unlocks `angle_mutex_` cleanly so a hung guest context cannot starve sibling sessions.

2. **Per-UID `VkDevicePool`, `bufferDeviceAddress` & Honest Vulkan 1.3 (`sku_vk13`, `FOLLOW-UPS.md` #2):**
   - `VkDevicePool` (`host/gfx/vulkan_device_pool.*`) gives each untrusted Android app UID (`uid >= 10000`) its own dedicated host `VkDevice`, hardware `VkQueue`, `VulkanSyncThread`, and per-UID VRAM accounting, with a strict cap (`<= 16` active app devices) and `15 s` idle-LRU eviction. System/privileged UIDs (`uid < 10000`) share the system `VkDevice`.
   - With cross-app device-local memory isolated per UID, `VkDevice` enables `VkPhysicalDeviceVulkan12Features::bufferDeviceAddress`, `VkPhysicalDeviceVulkan13Features` (`synchronization2`, `dynamicRendering`, `maintenance4`), and `QIV_VK_OP_vkGetBufferDeviceAddress` (`QIV_VK_WIRE_PROTOCOL_VERSION = 4`, `QIV_VK_OPCODE_TABLE_HASH = 0x4794dda3ad649715`).
   - `highest_fully_backed_api()` advertises Vulkan 1.3 (`0x403000` / `4206592`) and boots `androidboot.product.vendor.sku=vk13` (`sku_vk13/android.hardware.vulkan.version-1_3.xml`) only when host device and per-UID pool satisfy every Vulkan 1.3 requirement.

3. **Real Guest `dma_fence` / `sync_file` Fences (`FOLLOW-UPS.md` #6):**
   - `QivAsgControlPage` adds a 64-entry `sync_done_ids[]` completion ring (`sync_done_head` @ offset `384`, `sync_reset_epoch` @ offset `388`) and `QIV_ASG_IOCTL_CREATE_SYNC_FENCE` (`0x15`) with strict quotas (`64` pending fences/fd, `512` global, `-ENOSPC` on overflow) and automatic `-EPIPE`/`-ENODEV` error-signaling on `release()`, `remove()`, or GPU worker crash reset.
   - `composer3-service.qiv` emits real signaled `sync_file` `PresentFence` fds (`0` `Invalid present fence` lines in SurfaceFlinger); `vulkan_qiv_icd.cpp` emits real async `sync_file` release fences in `vkQueueSignalReleaseImageANDROID` backed by globally unique `((ctx_id + 1) << 48) | seq` sync IDs.

4. **Query-Only AIDL `android.hardware.memtrack` HAL (`0.0%` Idle CPU):**
   - `android.hardware.memtrack-service.qiv` (`IMemtrack/default`) queries host `AngleBackend::uid_color_buffer_bytes(uid)` + `VkDevicePool::uid_vram_bytes(uid)` on demand via `QIV_ASG_IOCTL_QUERY_MEMTRACK` (`0x16`).
   - Kernel `qiv_asg.c` enforces `caller_euid == 0 || caller_euid == 1000` (`-EACCES` for all untrusted apps) and resolves `target_pid -> effective uid` under `rcu_read_lock()` in-kernel (eliminating `/proc/<pid>` SELinux exposure).

5. **`qiv_blk` `TRIM` / `DISCARD` (`FSCTL_SET_ZERO_DATA`) & Opt-In ZSTD ZRAM:**
   - `QIV_BLK_FLAG_DISCARD` (`1u << 2`) and `QIV_BLK_OP_DISCARD` (`3`) map Linux `REQ_OP_DISCARD` through a strict `in_flight == 0` FIFO barrier onto Win32 `FSCTL_SET_ZERO_DATA` on NTFS sparse RW images, with overflow/alignment/RO validation (`validate_blk_discard_range`).
   - Linux `6.1.193` enables `CONFIG_CRYPTO_ZSTD=y` while keeping `lz4` default; `init.qivplayer.rc` switches `/sys/block/zram0/comp_algorithm` to `zstd` strictly before `swapon_all` when `androidboot.qiv_zram_algo=zstd` is supplied.

---

## 2. Candidate Stage Provenance (`aosp16-7b6a`)

| Artifact | SHA-256 |
|---|---|
| `bzImage` (Linux `6.1.193` dev #15) | `698fe60153cc6f05ba7df3edd0516ff34a00c5e99a586e9e96dbee6ed37ac498` |
| `kernel.config` | `2b5c226b1e665083b3cd7189e692bf5a3e1833e15fd312088eca052e79413495` |
| `system.erofs.img` | `f3d294d2b4a695b934da624b395d65c11291c02c9d972e37f610d1745fb37845` |
| `vendor.erofs.img` | `5a0e142b525a8a9ce649cc2f0abc0199f2bb3eeed0142e0e77887bbda2b9268e` |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` |
| `manifest-pinned.xml` | `b9bddab071ea9f2845e88899b1ac795fa5ae8b470942e987da719c32339c3025` |

ABI fingerprints: `asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_handle_ints=12`.

---

## 3. Verification Matrix & Measured Gate Results

| Gate / Check | Result | Key Measured Evidence |
|---|---|---|
| Windows `clang-cl-relwithdebinfo` (`/W4 /WX`) + `~[hw]` | **PASS** | `225 / 225` test cases (`123,762` assertions), `0` warnings |
| Windows `clang-cl-release` (`/W4 /WX`) + `~[hw]` | **PASS** | `223 / 223` test cases (`123,688` assertions), `qiv_gpu_worker.exe` `3.52 MB`, `qivplayer.exe` `5.66 MB` |
| `tools/run_clang_tidy.ps1` | **PASS** | `65` host C++ files, `0` warnings |
| WSL2 `tools/ci_linux_check.sh` (all 8/8 checks) | **PASS** | Hygiene (`169` SPDX), Feature Evidence (`24` XMLs), ShellCheck, C11/C++23 ABI ASan/UBSan, `qiv_adbd` ASan, guest `libEGL`/`libGLESv2`, `GpuWorkerIpc` libFuzzer (`20,000` runs, `0` crashes/leaks), `VideoWire` libFuzzer (`20,000` runs), Mesa Lavapipe+VVL (`0` errors, `0` leaks), VkWire validation oracle (`62,116` units, `60 s`, `0` aborts) |
| Live WHPX `[phase7b][hw][gpu_proc]` | **PASS** (`81` asserts, `150.7 s`) | Low-IL `0x1000`, `android.hardware.vulkan.version=4206592` (`1.3.0`), `dEQP-VK.info.device_mandatory_features` **PASS** (`515 us`), `QIV_VK3D_CAPS api=1.3 dyn_render=1 sync2=1 etc2=1 astc=1`, `IMemtrack` `18,244 KB -> 0` & `untrusted_app` `EACCES` (`errno=13`), `0` `Invalid present fence` lines, cross-process HW video `ENCODE_DECODE_PASS` (`61.3 / 223.0 fps`), `84.9 MiB` live NTFS `TRIM` reclaim, live GPU worker crash recovery (`restarts=1`, identical kernel `boot_id`, `+168` post-restart frames, `Settings` relaunched), `0` AVCs, `idle_cpu=0.428%`, `0` readbacks, `0` HLT, `stop_ms=137.1` |
| Live WHPX `[gpu_worker][hw],[hal][memtrack][hw],[phase7b][hw][hwvideo]` | **PASS** (`7/7`, `237` asserts) | `1080p_enc_dec=PASS`, `sigkill_reclaim_ms=83.7`, `idle_cpu=0.622%`, `0` AVCs, `0` readbacks, `#21` sibling non-starvation PASS, Low-IL sandbox self-test PASS, abrupt `TerminateProcess` recovery PASS |
| Live WHPX `[phase7a5][hw][vulkan]` | **PASS** (`2/2`) | `api=4206592 (vk13)`, `t4_rate=2578->3364Hz(max=3ms)`, `t2_stall=2207ms(frames=110)`, `t1_hostile=56848iters/60004ms`, `idle_cpu=0.000%`, `leaked_vk=0`, `avcs=0` |
| Live WHPX `[phase7a5][hw][features]` | **PASS** (`57` asserts) | `sku=angle` (`59` exact golden) & `sku=vk13` (`62` exact golden), `0` unbacked features |
| Nightly Filter Audit (`tools/run_hw_nightly.ps1`) | **PASS** | `60` disjoint filters covering `123 / 123` `[hw]~[soak]` tests (`0` duplicates, `0` missing) |

---

## 4. ZRAM Compression Benchmark (`AndroidProfile::Low`, 4 GiB Guest)

| Algorithm | `comp_algorithm` | `orig_data_size` | `compr_data_size` | `mem_used_total` | Raw Ratio | Total RAM Ratio | Default Status |
|---|---|---:|---:|---:|---:|---:|---|
| **LZ4** | `[lz4] zstd` | `193,421,312 B` | `50,871,429 B` | `54,558,720 B` | `3.80x` | `3.55x` | **Default** (lowest decompression latency for gaming) |
| **ZSTD** | `lz4 [zstd]` | `109,830,144 B` | `17,715,758 B` | `18,894,848 B` | `6.20x` | `5.81x` | **Opt-in** (`androidboot.qiv_zram_algo=zstd` for `<=8 GB` RAM hosts) |

---

## 5. Closed `FOLLOW-UPS.md` Items

- **`#1` / `#14`:** Sandboxed `qiv_gpu_worker.exe` process boundary + per-UID `VkDevice` + Vulkan 1.3 (`sku_vk13`) + indirect-draw blast-radius isolation.
- **`#2`:** Per-UID `VkDevicePool` eliminates cross-app device-local memory sharing.
- **`#6`:** Real kernel `dma_fence` / `sync_file` fences in `/dev/qiv_asg`, `composer3-service.qiv`, and `vulkan_qiv_icd.cpp`.
- **`#13`:** Live `GpuWorkerSupervisor` + `QIV_ASG_IOCTL_WAIT_RESET` GPU worker crash recovery without VM reboot.
- **`#18`:** `VmBeforeDeviceSetGuard` enforces `Vm` stop/join before `DeviceSet` teardown in all host product entrypoints.
- **`#21`:** Bounded `QivHostRingIOStream::writeFully` + out-of-process `qiv_gpu_worker.exe` prevent hung guests from starving sibling ANGLE contexts.
