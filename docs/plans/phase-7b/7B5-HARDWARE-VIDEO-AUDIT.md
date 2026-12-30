<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7B.5 — Hardware Video Decode & Encode (AIDL Codec2 + Windows D3D11VA / Media Foundation) Audit

- **Date:** 2026-12-30
- **Branch:** `feat/phase-7b5-hardware-codec2`
- **Candidate AOSP 16 Image & Kernel:** `..\qiv-deps\stage\aosp16-7b5` (AOSP 16 built with `out=/mnt/wsl/aosp-out` ext4; Linux 6.1.193 candidate `bzImage` built with `CONFIG_QIV_VIDEO=y` and 0 warnings; `dump.erofs --ls` verified `/bin/hw/android.hardware.media.c2-service.qiv`, `/etc/media_codecs_qiv_c2.xml`, `/etc/seccomp_policy/qiv-codec2-x86_64.policy` in `vendor.erofs.img`, `debug.stagefright.c2inputsurface=-1` in `/build.prop`, and zero `QivVideoTestApk` inside `system.erofs.img`; live `..\qiv-deps\stage\aosp16` and live `build\guest\bzImage` verified byte-identical before and after)

---

## 1. Architecture & Contracts

1. **Paravirtual QivBus Video Device ABI (`common/include/qiv/abi/qiv_bus_abi.h`, `common/include/qiv/abi/qiv_video_abi.h`, `common/include/qiv/abi/qiv_video_slot_state.h`, `common/include/qiv/video_wire_validation.hpp`):**
   - Preserves the frozen Phase 7A.5 ABI verbatim (`QIV_ASG_VERSION == 2`, `QIV_VK_WIRE_PROTOCOL_VERSION == 4`, `QIV_VK_OPCODE_TABLE_HASH == 0x4794dda3ad649715`, `QIV_GRALLOC_HANDLE_NUM_INTS == 12`, `sizeof(QivAsgControlPage) == 4096`).
   - Adds `QIV_DEV_VIDEO = 9` with cache-line-aligned `QivVideoControlPage` (`4096 B`), `QivVideoReq` (`128 B`), `QivVideoRsp` (`64 B`), 16-slot bounded SPSC submit/complete rings, sequential single-`sg_slot` reuse (`sg_page_count == ceil(max(payload_bytes, out_capacity_bytes) / 4096)`), overflow-safe NV12 4:2:0 crop clamping (`clamp_video_crop_rect`), strided NV12 copy (`copy_strided_nv12_crop`), and `QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED` async backpressure signaling.
   - Validates every wire field, scatter-gather GPA page list (snapshotted into host-local memory once to eliminate guest-shmem TOCTOU), NV12/coded-frame size bound, and per-UID (`<= 4` dec / `<= 2` enc) / global (`<= 16`) session quota before host GPU or Media Foundation execution; continuously fuzzed via `guest/tests/fuzz_video_wire.cpp`.
2. **Linux 6.1 Guest Kernel Driver (`guest/kernel/drivers/qiv/qiv_video.c`, `Kconfig`, `Makefile`, `linux-6.1-qiv-x86_64.fragment`):**
   - Exposes `/dev/qiv_video` (`0660 mediacodec mediacodec`, `qiv_video_device` SELinux type with `allowxperm mediacodec qiv_video_device:chr_file ioctl { 0x5601-0x5606 }`, `neverallow appdomain qiv_video_device`).
   - Enforces W1 kernel-stamped `caller_uid` / `caller_tgid` ownership (stored per session on `fh` so cross-context `qiv_video_release()` teardown never hits owner mismatch), `READ_ONCE` atomic `active_sessions` reads in `QIV_VIDEO_IOC_GET_CAPS`, order-0 `alloc_page` scatter-gather DMA with 4-slot quarantine (`QivVideoSgSlotTracker`) preventing DMA page use-after-free on timeout/signal interruption, orphan timed-out `CREATE_SESSION` reaping (`QivVideoOrphanCreateTracker`), fixed `jiffies` RPC deadline, `kref`-managed `qiv_video_dev` lifetime on `remove()`, and unconditional `qiv_video_release()` teardown on `SIGKILL`.
3. **Zero-CPU-Readback D3D11 Surface Bridge & Windows D3D11VA / Media Foundation Backend (`host/gfx/angle_backend.{hpp,cpp}`, `host/devices/qiv_video_backend.hpp`, `host/gfx/video_codec_backend.{hpp,cpp}`):**
   - `AngleBackend` exposes `get_adapter_luid()`, `copy_video_shared_to_color_buffer()`, `copy_color_buffer_to_video_shared()`, and bounded shared-handle caching (`evict_video_shared_handle` invoked before handle closure), verifying the 128-bit `ColorBufferToken` in constant time (`token_equal`) and performing GPU-to-GPU shared keyed-mutex texture copies with `cpu_readback_count() == 0`.
   - `MfD3D11VideoBackend` dynamically resolves Windows Media Foundation (`mfplat.dll` — zero proprietary vendor SDKs or FFmpeg blobs), verifies hardware D3D11VA decoder profile silicon support (`ID3D11VideoDevice::GetVideoDecoderProfile`), uses per-session locks for concurrent sessions, handles `WAIT_ABANDONED` keyed-mutex release, maintains a 12-texture NV12 encoder input pool (matching `max-video-encoder-input-buffers=12`), supports sync+async MFTs with `MF_E_TRANSFORM_STREAM_CHANGE` adaptive resolution switching (`360p -> 1080p`), dynamic bitrate updates, `IMF2DBuffer::Lock2D` strided CPU fallback, and `ID3D11VideoContext1` / `ID3D11VideoProcessor` NV12 <-> RGBA blits with BT.601/BT.709/BT.2020 color-space mapping and exact visible-aperture crop (`1920x1088 -> 1920x1080`, `640x368 -> 640x360`).
4. **Zero-Idle Host Dispatcher & Teardown (`host/devices/qiv_video.{hpp,cpp}`, `host/devices/device_set.{hpp,cpp}`, `host/app/main.cpp`):**
   - Event-driven `QivVideoDevice` wakes strictly on guest doorbells (`0%` idle CPU), snapshots SG page GPAs once before validation/DMA, suppresses spurious IRQs if a response push ever times out, updates `active_sessions` atomically, and enforces strict LIFO teardown (`devices -> video_backend -> angle_backend`) with `destroy_all_sessions()` reclaiming every live session and surface without deadlocking.
5. **Guest AIDL Codec2 HAL Service & AOSP 16 Media Config (`guest/android/hardware/qiv/codec2/*`, `guest/android/hardware/qiv/gralloc/allocator.cpp`, `guest/android/device/qiv/qivplayer/*`):**
   - Ships `android.hardware.media.c2-service.qiv` (`IComponentStore/default`, `user mediacodec`, `group mediacodec`) with least-privilege Minijail seccomp policy (`qiv-codec2-x86_64.policy`, `process_vm_readv` removed) and captures `AIBinder_getCallingUid()` in `QivC2Store::createComponent()` for per-app `on_behalf_uid` quota accounting.
   - Dynamically advertises only host-supported codecs (`c2.qiv.{avc,hevc,vp9,av1}.decoder` with `concurrent-instances max="4"`, `c2.qiv.{avc,hevc}.encoder` with `concurrent-instances max="2"`) at rank `0x80` ahead of AOSP `mediaswcodec` (`c2.android.*`), preserving automatic truthful software fallback when `/dev/qiv_video` reports `supported_codecs_mask == 0`.
   - Retries async backpressure (`EAGAIN` / `QIV_VIDEO_FLAG_INPUT_NOT_CONSUMED`) without dropping frames, drains multi-packet EOS encoder queues via `cloneAndSend`, handles adaptive CPU ByteBuffer scratch growth, emits `QIV_VIDEO_OP_CONFIGURE` on dynamic bitrate changes, skips unused guest shadow `memfd` allocations for GPU-only `VIDEO_DECODER` YUV Gralloc5 buffers (`qiv_gralloc_yuv_needs_shadow_mem()`), sets `debug.stagefright.c2inputsurface=-1` for AOSP 16 `MediaCodec.createInputSurface()`, and keeps `QivVideoTestApk` (`com.qivplayer.videotest`) staged strictly outside `system.erofs.img`.

---

## 2. Candidate Image & Kernel Hashes (`..\qiv-deps\stage\aosp16-7b5`)

| Artifact | SHA-256 | Notes |
|---|---|---|
| `system.erofs.img` | `ae671f2819ec2d8016892b8719eb702abe19112db63bd4fd3db058a0d06fcd71` | `dump.erofs --ls`: zero `QivVideoTestApk` in `/system/app` |
| `vendor.erofs.img` | `21ac432d95b1d7bbe37e4f256f0df0a2ff1543ed881d3449c429fbba0dfb755a` | `dump.erofs --ls`: `/bin/hw/android.hardware.media.c2-service.qiv` (`group mediacodec`, multi-packet EOS drain), `/etc/media_codecs_qiv_c2.xml` (`max="4"` dec / `max="2"` enc), `/etc/seccomp_policy/qiv-codec2-x86_64.policy` (no `process_vm_readv`), `allowxperm 0x5601-0x5606`, `/build.prop` (`debug.stagefright.c2inputsurface=-1`) |
| `android-ramdisk.cpio.gz` | `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53` | Matches manifest |
| `userdata.ext4.img` | `054ec850ad500917a99334f54fd758f6cfeb1d6d5cdcff126b3137facc49f2e1` | Clean candidate userdata |
| `bzImage` (candidate 6.1.193) | `b4c4b9920dd7afb3a7f3d588b5b7afa9c8b9fb8ca55900ffbb0551856c2cb0aa` | `CONFIG_QIV_VIDEO=y` (4-slot SG quarantine, orphan create reaper, `kref` remove, per-session owner teardown, `READ_ONCE` `active_sessions`), 0 warnings |
| `kernel.config` | `8bf31c02db3ef8e09a819bc2505704291d42e16f7a4dae884def94a18cd4d6a7` | Hardened stripped Linux 6.1.193 config |
| `qiv_video_test.apk` (dev-only staged) | `230a76d86db0c3a998ecf4bc68f93d833ad26ae384db77f0245e443dee156d5e` | `com.qivplayer.videotest` (`list`, `encode_decode` w/ AVC/HEVC/VP9/AV1 + non-black OES & luma pixel assertions, `stress_hold`, `sw_fallback`); excluded from `/system/app`, `shipping`, `*-user` |
| `IMAGE_MANIFEST.json` | `d0317188592f41c2478d03e0306a6ebb27134c81f2e18ed9d8083c8109bdc4df` | Schema 1, `flavour=dev`, ABI frozen (`asg=2`, `vk_wire=4`, `vk_opcode_hash=0x4794dda3ad649715`, `gralloc_ints=12`) |

**Untouched Live Stage & Live Kernel Verification (Verified Byte-Identical Before & After):**
- Live `..\qiv-deps\stage\aosp16\system.erofs.img`: `830b5de3bc00ba90410891a31ce61eebf6eef638d45f10eae1fb24cba350c471`
- Live `..\qiv-deps\stage\aosp16\vendor.erofs.img`: `d45276aa66bef64596029062f3b631c00486bcbc3a8eb60343cbe879af99fdb2`
- Live `..\qiv-deps\stage\aosp16\android-ramdisk.cpio.gz`: `fdae1690469f319ed719a05b6d28e39635d90ca21024bed048985233f93daa53`
- Live `..\qiv-deps\stage\aosp16\userdata.ext4.img`: `9ea9cce17cfc92ea252572c05eb652702363065e134c6333de510d39d79cbd35`
- Live `..\qiv-deps\stage\aosp16\IMAGE_MANIFEST.json`: `8479766d4d90a5e00bc982bfbb4c07bf76c96d898f09a9ea3930fe17a7445ebc`
- Live `build\guest\bzImage`: `fa6ee9a970d2d7babcd601e68b663195b7865c13131fda5b0c4eb074dd627558`

---

## 3. Live WHPX Hardware Gates (`QIV_AOSP_STAGE_DIR=..\qiv-deps\stage\aosp16-7b5`)

All 4 gates executed sequentially with `qivplayer.exe` closed, isolated disposable `%TEMP%` userdata, and strict gate flags enabled (`0` skips):

| Filter | Result | Assertions | Key Measured Telemetry |
|---|---|---:|---|
| `[phase7b][hw][hwvideo]` | **PASS** (`0` skip) | `91` | **Part A (Hardware Codec2, NVIDIA GeForce RTX 3060):** `/dev/qiv_video` (`0660 mediacodec mediacodec`, `qiv_video_device`, `allowxperm 0x5601-0x5606`) & `IComponentStore/default` alive; `mask=0x3f` (all 6 `c2.qiv.*` codecs registered as `hw=true,vendor=true` defaults ahead of `c2.android.*`); 1080p H.264 GPU Surface encode (`>= 30 fps`) & 1080p60 H.264 (`>= 60 fps`), HEVC, VP9, and AV1 Surface decode with non-black OES SurfaceTexture pixel readback verification + 640x360 ByteBuffer round-trip (`nonzero_y > 0`) PASS; `SIGKILL` app + `mediacodec` reclaim to `live_sessions=0`, `live_surfaces=0` in `75.2 ms` (`<= 500 ms`) with clean fresh-session recovery; `idle_cpu=0.234%`, `avcs=0`, `readbacks=0`, `hlt=0`, `stop_ms=32.6 ms`. **Part B (Software Fallback, `enable_video=true, video_backend=nullptr`, `mask=0x0`):** `c2.android.avc.decoder` PASS, `avcs=0`, `hlt=0` |
| `[phase7b][hw][display_hz]` | **PASS** (`0` skip) | `140` | `modes=60/90/120/144+rot`, `live_rot=1920x1080->1080x1920->1920x1080`, `headroom=0.367`, `adpf_cycles=16`, `idle=0.623%`, `stop_ms=38.6 ms`, `avcs=0`, `readbacks=0`, `hlt=0`; Part B opt-in `S3.6` `kalama/Qualcomm/SM8550` PASS |
| `[phase7b][hw][hal_realism]` | **PASS** (`0` skip) | `70` | `batt=96% discharging`, `accel_std=0.00596`, `gyro_std=0.00074`, `pre_idle=0.698%`, `post_idle=0.622%`, `avcs=0` |
| `[phase7a][hw]` | **PASS** (`0` skip) | `33,811` (`11` tests) | `gpu=NVIDIA GeForce RTX 3060`, `submissions=381`, `transcoded=4`, `idle_cpu=0.976%`, `hlt=0`, `readbacks=0/0`, `stop_ms=15.0 ms`, `leaked_vk=0`, `avcs=0` |

---

## 4. Fuzzing, Static Analysis & CI Verification

- **Linux CI (`tools/ci_linux_check.sh` — 8/8 PASS):** Hygiene (`spdx_files=166`), Supply-Chain Pins (`19/5/1`), Digitalis Proxy Self-Test (`9/9`), Feature Evidence (`23/23`), ShellCheck, C11/C++23 ABI (`qiv_video_abi.h` + `qiv_video_slot_state.h`) + SPSC ASan/UBSan, `qiv_adbd` ASan, `libEGL_qiv.so`/`libGLESv2_qiv.so`, `fuzz_vulkan_wire` (`20,000` runs), `fuzz_qiv_net_ipv6` (`20,000` runs), `fuzz_gnss_gpx` (`20,000` runs), `fuzz_audio_capture` (`20,000` runs), `fuzz_display_sync` (`20,000` runs), **`fuzz_video_wire` (`20,000` runs incl. crop clamp, strided NV12 copy, SG slot quarantine, orphan create reaper & `qiv_c2_catalog.hpp` helpers, 0 crashes/leaks/UB)**, Lavapipe + VVL (`validation_errors=0`, `leaked_handles=0`), and 60 s Lavapipe Oracle Fuzz (`63,009` units, `0` validation aborts).
- **D16 Nightly Hardware Inventory (`tools/run_hw_nightly.ps1`):** `57` disjoint `[hw]~[soak]` filters = `111` tests, `DUPS=0`, `MISSING=0`, `EXTRA=0`.
- **Windows Tooling:** `clang-cl-relwithdebinfo` (`~[hw]` `213/213` PASS; `[video][hw]` `3/3`, `138` assertions incl. shared-handle cache/eviction, `ID3D11VideoContext1` BT.2020/BT.709/BT.601 mapping, `12`-slot encoder pool, and live `360p -> 1080p` `MF_E_TRANSFORM_STREAM_CHANGE` + dynamic bitrate) and `clang-cl-release` (`~[hw]` `211/211`, `123,420` assertions) built `/W4 /WX` with `0` warnings; `clang-tidy` passed (`64` files, `0` warnings).
