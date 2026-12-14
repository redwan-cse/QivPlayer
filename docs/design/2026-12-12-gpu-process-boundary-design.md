<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# GPU Process Boundary Design (Phase 7A.5 S2.10)

**Status:** proposed (for owner review in Wave 2 PR `#31`; implementation deferred to its own phase per D13).
**Related issues:** `#6` (F1 Vulkan decoder / host GPU driver isolation), `#9` (F4 honest Vulkan 1.3 via per-uid `VkDevice`), `#23` (N3 device-local memory residual), `#14` (F9 non-blocking presentation hand-off).
**Follow-up anchor:** `docs/plans/phase-7a5/FOLLOW-UPS.md` items 1, 2, and 14.

---

## 1. Purpose and Threat Boundary

Phase 7A.5 Waves 1–2 harden the paravirtual graphics stack inside `qivplayer.exe`: per-uid quotas (`#13`), 128-bit ColorBuffer capability tokens (`#8`, `#22`, `#25`), deferred lifetime retirement and pool waits (`S2.3`–`S2.4`), draw-time state and SPIR-V reachability checks (`S2.5`), shared-queue semaphore stall guards (`S2.6`), non-blocking compositor presentation (`S2.7`), honest Vulkan 1.2 caps (`S2.8`), and a `VK_LAYER_KHRONOS_validation` fuzz oracle (`S2.9`).

As stated in `docs/design/2026-12-12-phase-7a5-hardening-design.md` §2, one fundamental limit remains while graphics backends run in-process: **a memory-corruption bug in the host GPU driver (WDDM user-mode Vulkan ICD, D3D11 UMD, or shader compiler) reachable through valid Vulkan or GLES still executes inside the VMM process**, with full access to guest RAM slabs, WHPX partition handles, host files, and the user's Windows session token.

This document defines the out-of-process boundary (`qiv_gpu_worker.exe`) so all subsequent Phase 7A.5 and Phase 7B work stays cleanly separated from internal graphics tables and never widens the future extraction cost.

---

## 2. Process Split: What Moves and What Stays

```text
+-------------------------------------------------------+       +------------------------------------------------------+
| qivplayer.exe (VMM + UI, Normal User Token)           |       | qiv_gpu_worker.exe (Sandboxed Low-IL GPU Process)    |
|                                                       |       |                                                      |
|  WHPX Partition + vCPUs + SlabAllocator (guest RAM)   |       |  VulkanBackend (VkInstance + per-uid VkDevice pool)  |
|  QivBus + QivBlk + QivAdb + QivNet + QivAudio         |       |  VulkanWireDecoder + vulkan_cmd_replay               |
|  QivAsgDevice (control ring, quota, 4 MiB slot alloc) |<=====>|  VulkanResourceTable + VulkanRetireQueue             |
|     - per-slot anonymous pagefile section handles     | IPC + |  VulkanSyncThread + SPIRV-Tools validator            |
|     - per-slot wake / guest-IRQ event handles         | 4 MiB |  AngleBackend (D3D11/ANGLE GLES 3.0 + ColorBuffers)  |
|  D3D11SwapChain + D3D11Compositor + FramePresenter    | slots |  RenderThread (per-ASG-slot worker threads)          |
|  ImGui Shell + InstanceManager                        |<------|  TextureTranscoder (dedicated compute D3D11 device)  |
|     - opens shared DXGI textures READ-ONLY            | DXGI  |  ShaderDiskCache (pre-opened cache dir / IPC blob)   |
+-------------------------------------------------------+  NT   +------------------------------------------------------+
                                                         handles
```

### 2.1 Components Moving to `qiv_gpu_worker.exe`

- **Vulkan stack:** `VulkanBackend`, host `VkInstance` and `VkDevice`s, `VulkanWireDecoder`, `vulkan_cmd_replay`, `VulkanResourceTable`, `VulkanRetireQueue`, `VulkanSessionRegistry`, `VulkanSyncThread`, `vulkan_spirv_validator` (`SPIRV-Tools`), and `TextureTranscoder` (ASTC/ETC2 compute D3D11 device).
- **ANGLE / GLES stack (`AngleBackend`, `RenderThread`, `ColorBuffer` registry, emugen decoders):** **Moves together with Vulkan into `qiv_gpu_worker.exe`.**
  - **Why ANGLE moves too:**
    1. **Same untrusted attack surface:** ANGLE's GLSL-to-HLSL translator, D3D11 UMD (`d3dcompiler` / IHV shader compiler), and emugen command stream parse untrusted guest GPU input just like Vulkan. Leaving ANGLE in `qivplayer.exe` would leave a guest-reachable GPU driver inside the VMM process.
    2. **Tight interop coupling:** `handle_bind_android_color_buffer`, `authorize_color_buffer`, `copy_vulkan_shared_to_color_buffer`, and `VkCopyState` share ColorBuffer metadata, 128-bit capability tokens, and D3D11↔Vulkan shared NT handles under low-latency locks. Co-locating ANGLE and Vulkan avoids cross-process hops on every Vulkan swapchain bind/present and keeps all ColorBuffer allocation & token verification in one graphics trust domain.
    3. **Clean VMM UI surface:** Leaving only `D3D11SwapChain`, `D3D11Compositor`, and `FramePresenter` in `qivplayer.exe` means the VMM process never compiles guest shaders, never runs guest GL/Vulkan state machines, and only composites validated read-only DXGI textures.

### 2.2 Components Staying in `qivplayer.exe`

- WHPX partition, vCPU threads, and `SlabAllocator` (all general guest RAM).
- `QivBus`, `QivAsgDevice` control-ring handler (`CREATE_CTX`, `DESTROY_CTX`, `ABORT_CREATE`), `GuestPrincipal{uid, tgid}` extraction, `AsgContextQuota`, and `AsgAperture` slot allocator.
- All non-GPU paravirtual devices (`qiv_blk`, `qiv_adb`, `qiv_net`, `qiv_audio`, `qiv_touch`, `qiv_balloon`).
- Host UI window, `D3D11SwapChain`, `D3D11Compositor`, `FramePresenter`, and `InstanceManager`.

---

## 3. ASG Shared-Memory Transport (Zero Guest RAM Exposure)

Today `host/vmm/asg_aperture.cpp` reserves 512 MiB (`QIV_GPA_ASG_BASE = 0xC000_0000`, 128 × 4 MiB slots) via a single `VirtualAlloc(MEM_RESERVE)` and commits slots with `VirtualAlloc(MEM_COMMIT)` before calling `WHvMapGpaRange`. Private `VirtualAlloc` pages cannot be selectively mapped into a child process.

Under the GPU process architecture:

1. **Per-slot anonymous pagefile-backed sections:**
   - `AsgAperture` reserves the 512 MiB guest aperture virtual range using `VirtualAlloc2(..., MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, ...)` and splits it into 128 aligned 4 MiB placeholders via `VirtualFree(..., 4 MiB, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)`.
   - On `CREATE_CTX` (after `AsgContextQuota::try_acquire` succeeds), `AsgAperture::allocate_slot()` creates a dedicated **unnamed** 4 MiB section with `CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, 0, QIV_ASG_SLOT_SIZE, nullptr)`, maps it into the exact 4 MiB placeholder in `qivplayer.exe` via `MapViewOfFile3(..., MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, ...)`, zeroes the 4 MiB view, and maps that range into the WHPX partition via `WHvMapGpaRange`.
   - `qivplayer.exe` duplicates **only that 4 MiB section handle** into `qiv_gpu_worker.exe` via `DuplicateHandle` with `FILE_MAP_READ | FILE_MAP_WRITE` (never `SECTION_ALL_ACCESS` and never any named global section) and sends `(ctx_id, flags, GuestPrincipal{uid, tgid}, duplicated_section_handle, wake_event_handle)` over a private anonymous/named control pipe (`\\.\pipe\qiv_gpu_<pid>_<nonce>` with a DACL granting access only to the current user SID and the worker's restricted token).
2. **Strict memory isolation guarantee:**
   - `qiv_gpu_worker.exe` maps only the 4 MiB section handles for currently active ASG slots.
   - `SlabAllocator` guest RAM slabs, `QivBus` control rings, host heap, and WHPX partition handles are **never** backed by sections shared with the worker and are **never** duplicated into it. Even full arbitrary code execution inside `qiv_gpu_worker.exe` can read or write only the 4 MiB ASG ring buffers of active graphics contexts.
3. **Doorbell & IRQ signaling:**
   - Guest → GPU wakeup: `QivAsgDevice` already sets a per-slot Win32 auto-reset `HANDLE wake_event`; duplicating that `HANDLE` (`EVENT_MODIFY_STATE | SYNCHRONIZE`) into `qiv_gpu_worker.exe` preserves 0% idle CPU wait latency without polling.
   - GPU → Guest IRQ: `qiv_gpu_worker.exe` writes `QivAsgContextHeader` / `from_host` ring bytes inside the shared 4 MiB slot and sends a compact 16-byte notification (`{kind = ContextIrq | SyncIrq, ctx_id_or_sync_id}`) over a lock-free IPC ring/pipe to `QivAsgDevice`, which sets `irq_bitmap` and triggers `WHvCreateTrigger` / IOAPIC IRQ. `qiv_gpu_worker.exe` holds no WHPX handle.
4. **Slot teardown & memory reclamation:**
   - On `DESTROY_CTX` (or `ABORT_CREATE`), `QivAsgDevice` sends `CLOSE_CTX(ctx_id)` to the worker, waits boundedly for worker unmap acknowledgment (or kills/restarts a wedged worker), calls `WHvUnmapGpaRange`, unmaps the placeholder view (`UnmapViewOfFile2(..., MEM_PRESERVE_PLACEHOLDER)`), and closes the section handle. Physical commit returns to the OS immediately once both processes unmap.

---

## 4. Frame Hand-Off to the UI Process

Presentation remains **zero CPU readback** and preserves the S2.7 invariant that the compositor never waits on an app session:

| Object | Owner | Access in `qiv_gpu_worker.exe` | Access in `qivplayer.exe` (UI) |
|---|---|---|---|
| Guest `ColorBuffer` D3D11 / Vulkan textures | `qiv_gpu_worker.exe` | Read/Write (`AngleBackend`, `VulkanBackend`) | None (never exported directly) |
| Present ring textures (`N = 3` RGBA8 `ID3D11Texture2D` per display, matching current resolution) | `qiv_gpu_worker.exe` (creates & resizes) | Write via `IDXGIKeyedMutex` (AcquireSync key `0`, ReleaseSync key `0`) | Read-only via `ID3D11Device1::OpenSharedResource1` + `IDXGIKeyedMutex` + SRV |
| Shared NT `HANDLE` (`IDXGIResource1::CreateSharedHandle`) | Duplicated from worker to UI over control pipe | Created with `DXGI_SHARED_RESOURCE_READ` (no global name!) | Opened read-only; cached by `(surface_gen, slot_idx)` in `FramePresenter` |
| `IDXGISwapChain1` + `D3D11Compositor` | `qivplayer.exe` | None | Owns desktop presentation & ImGui overlay |

**Present flow:**
1. When SurfaceFlinger / HWC3 calls `rcPostColorBuffer` inside `qiv_gpu_worker.exe`, `AngleBackend` checks `color_buffer_vk_copy_state()` without waiting (S2.7). If `Ready` (or GLES-only), the worker acquires the next free present-ring slot (`AcquireSync(0, 0)` non-blocking; if UI still holds it, picks the other non-displayed slot in the triple buffer), performs one GPU-to-GPU `CopyResource` into the present-ring texture, releases the keyed mutex (`ReleaseSync(0)`), and posts `{surface_gen, slot_idx, frame_seq, width, height, y_inverted}` to `qivplayer.exe`.
2. `qivplayer.exe` updates `FramePresenter` atomically and wakes the UI thread (`PostMessage` / swapchain waitable handle). `D3D11Compositor` samples the read-only SRV under `AcquireSync(0, 16)` (bounded non-stalling timeout; on timeout keeps previous frame) and presents to `IDXGISwapChain1`.
3. On display resize or worker restart, `qiv_gpu_worker.exe` allocates a new `surface_gen` triple-buffer set and sends the new duplicated NT handles; `qivplayer.exe` drops the old SRVs once the new generation presents its first frame.

---

## 5. Windows Sandbox Configuration

`qiv_gpu_worker.exe` launches suspended via `CreateProcessAsUserW` with `EXTENDED_STARTUPINFO_PRESENT` and a tightened security envelope, then drops privileges immediately after WDDM adapter initialization (two-stage warmup if required by IHV ICDs, or direct restricted launch when validated on NVIDIA/AMD/Intel):

### 5.1 Token and Integrity Level
- **Restricted Token (`CreateRestrictedToken`):**
  - Flags: `DISABLE_MAX_PRIVILEGE | SANDBOX_INERT` (strips all token privileges including `SeChangeNotifyPrivilege` only if driver testing confirms compatibility; otherwise keep `SeChangeNotifyPrivilege` only).
  - Restricting SIDs / Deny-only SIDs: restrict to the user SID's logon/restricted GPU SID + `Everyone` (read-only system DLLs) and deny administrative/elevated SIDs (`BUILTIN\Administrators`, `NT AUTHORITY\Authenticated Users` write access).
- **Mandatory Integrity Level (`SetTokenInformation(..., TokenIntegrityLevel, ...)`):**
  - **Low Integrity (`S-1-16-4096` / `SECURITY_MANDATORY_LOW_RID`)**. This prevents the GPU process from writing to `%USERPROFILE%`, `%LOCALAPPDATA%\QivPlayer\instances\*` (Medium IL), registry `HKCU`, or sending window messages / opening handles to `qivplayer.exe` (UIPI + Mandatory Label No-Write-Up).
- **AppContainer / LPAC evaluation:**
  - AppContainer (`CreateAppContainerProfile` + `SECURITY_CAPABILITIES`) is the stronger long-term goal, matching Chromium's `lpac_gpu` work, but several Windows Vulkan ICDs and older NVIDIA/AMD driver packages fail `vkCreateInstance` or shader-cache queries without extra DriverStore/registry capabilities. Implementation should therefore ship Restricted Token + Low IL first and gate AppContainer behind a verified multi-IHV compatibility pass.

### 5.2 Job Object Limits (`CreateJobObjectW` + `SetInformationJobObject`)
- `JOBOBJECT_EXTENDED_LIMIT_INFORMATION`:
  - `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`: GPU worker cannot outlive `qivplayer.exe` (zero orphan workers on VMM crash).
  - `JOB_OBJECT_LIMIT_ACTIVE_PROCESS` with `ActiveProcessLimit = 1`: blocks spawning child processes (`cmd.exe`, `powershell.exe`, etc.).
  - `JOB_OBJECT_LIMIT_JOB_MEMORY`: hard virtual/commit ceiling (e.g. `max_ram_cap` + 4 GiB Vulkan host budget + 1 GiB driver headroom) so a driver leak triggers controlled worker OOM restart rather than starving Windows.
- `JOBOBJECT_BASIC_UI_RESTRICTIONS`:
  - `JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_EXITWINDOWS`.

### 5.3 Process Mitigation Policies (`PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY`)
- Enabled:
  - `PROCESS_CREATION_MITIGATION_POLICY_DEP_ENABLE | DEP_ATL_THUNK_ENABLE`
  - `PROCESS_CREATION_MITIGATION_POLICY_SEHOP_ENABLE`
  - `PROCESS_CREATION_MITIGATION_POLICY_FORCE_RELOCATE_IMAGES_ALWAYS_ON`
  - `PROCESS_CREATION_MITIGATION_POLICY_HEAP_TERMINATE_ALWAYS_ON`
  - `PROCESS_CREATION_MITIGATION_POLICY_BOTTOM_UP_ASLR_ALWAYS_ON | HIGH_ENTROPY_ASLR_ALWAYS_ON`
  - `PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON`
  - `PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON | IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON`
  - `PROCESS_CREATION_MITIGATION_POLICY_CHILD_PROCESS_CREATION_RESTRICTED_ALWAYS_ON`
- Explicitly **not** enabled in the GPU worker (driver requirement):
  - `PROHIBIT_DYNAMIC_CODE` (IHV shader compilers & LLVM-based Vulkan/D3D11 backends JIT native GPU/CPU helper code in-process).
  - `WIN32K_SYSTEM_CALL_DISABLE` (Windows D3D11/DXGI/Vulkan UMDs issue `D3DKMT*` syscalls routed through `win32u.dll` / `win32kbase.sys`).
  - `BLOCK_NON_MICROSOFT_BINARIES_ALWAYS_ON` (third-party IHV Vulkan ICDs such as `nvoglv64.dll`, `amdvlk64.dll`, `igvk64.dll`, and QivPlayer's own pinned `libEGL.dll` / `libGLESv2.dll` are not Microsoft-signed).

### 5.4 Minimum Resources the Sandbox Must Still Allow to GPU Drivers
- Read/execute access to `\SystemRoot\System32\*` and `\SystemRoot\System32\DriverStore\FileRepository\*` (WDDM UMDs, Vulkan ICDs, `d3d11.dll`, `dxgi.dll`, `vulkan-1.dll`).
- Read/execute access to the `qivplayer.exe` installation directory for pinned ANGLE DLLs (`libEGL.dll`, `libGLESv2.dll`, `d3dcompiler_47.dll`; see S4.7).
- Read access to `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` and `HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}` (GPU adapter & ICD discovery).
- `D3DKMT*` kernel calls via `win32u.dll` / `\Device\DxgKrnl` (no Win32 HWND creation required; all rendering is headless offscreen + shared NT textures).
- **Shader cache persistence:** Either zero direct filesystem writes (VMM reads/writes `vk_pipeline_cache.bin` and ANGLE blob cache on behalf of the worker over IPC with size caps) or a dedicated per-instance cache directory with an explicit Low-IL write ACL. Brokered IPC persistence is preferred because it lets the worker run with **zero filesystem write permissions**.

### 5.5 Sources Used
- Microsoft Learn, *CreateRestrictedToken* (`securitybaseapi.h`), *Mandatory Integrity Control*, and *Job Objects* (`SetInformationJobObject`, `JOBOBJECT_EXTENDED_LIMIT_INFORMATION`, `JOBOBJECT_BASIC_UI_RESTRICTIONS`).
- Microsoft Learn, *UpdateProcThreadAttribute* (`PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY` and `PROCESS_CREATION_MITIGATION_POLICY_*` flags).
- Microsoft Learn, *CreateFileMappingW*, *VirtualAlloc2*, *MapViewOfFile3* (`MEM_RESERVE_PLACEHOLDER` / `MEM_REPLACE_PLACEHOLDER`), and *WHvMapGpaRange* (Windows Hypervisor Platform).
- Microsoft Learn, *IDXGIResource1::CreateSharedHandle* and *ID3D11Device1::OpenSharedResource1* (`DXGI_SHARED_RESOURCE_READ`).
- Chromium Sandbox Architecture (`docs/design/sandbox.md`, `sandbox/policy/win/sandbox_win.cc` GPU process token, job, and mitigation exceptions for WDDM/IHV drivers).
- Mozilla Firefox Windows GPU Process & Sandbox (`security/sandbox/win/src/sandboxbroker/sandboxBroker.cpp` `SetSecurityLevelForGPUProcess`).

---

## 6. Crash and Restart Semantics

When `qiv_gpu_worker.exe` terminates unexpectedly (driver crash, TDR device removal, job memory limit, or VMM watchdog kill on unresponsive control pipe):

1. **Detection:** `qivplayer.exe` waits on the worker process handle and control pipe on a dedicated supervisor thread.
2. **Guest notification (fail-closed, zero hang):**
   - For every currently active ASG slot in `QivAsgDevice`:
     - Write `header->host_error = EPIPE` (32) and `header->state = QIV_ASG_CTX_STATE_ERROR` with release semantics.
     - Fire `notify_guest()` on every active slot so blocked guest `ioctl` / ring waits wake immediately.
     - Fire any pending Vulkan sync IRQs so guest fence waits unwind immediately.
   - `QivAsgDevice` closes the dead worker's duplicated slot section handles and rejects new `CREATE_CTX` calls with `-EAGAIN` / `-ENODEV` briefly until the replacement worker completes handshake.
3. **What the guest sees:**
   - **Vulkan apps (`vulkan.qiv.so`):** `QivVkConnection::transact()` observes `QIV_ASG_CTX_STATE_ERROR` / `host_error`, marks the connection dead, and returns `VK_ERROR_DEVICE_LOST`. The app tears down and recreates its `VkDevice` / `VkSwapchainKHR` (standard Android/Vulkan recovery).
   - **GLES / SurfaceFlinger / HWC3 (`libEGL_qiv.so`, `composer.cpp`):** `QivAsgClient` observes context error, marks the EGL display/context lost (`EGL_CONTEXT_LOST`), and HWC3/SurfaceFlinger reconnects on fresh ASG slots after the worker restarts (or Android's `surfaceflinger` restarts cleanly via `init` without rebooting the guest kernel).
   - **UI window (`qivplayer.exe`):** Retains the last presented frame (or displays a brief "Graphics backend restarting…" banner) and never crashes or loses guest VM state.
4. **Restart & circuit breaker:**
   - Supervisor spawns a fresh `qiv_gpu_worker.exe`, replays adapter LUID + caps handshake, establishes fresh present-ring DXGI textures, and re-enables `CREATE_CTX`.
   - Circuit breaker: at most **3 automatic restarts within 60 seconds**. On the 4th crash within 60 seconds, fall back to ANGLE-only (if Vulkan was active) or halt the VM with a clear error banner rather than spinning infinitely.

---

## 7. One `VkDevice` per App UID (Unlocking `bufferDeviceAddress` and Honest Vulkan 1.3)

Today every guest Vulkan session shares one host `VkDevice` and one `VkQueue` inside `VulkanBackend`. That single shared device is the root cause of three limitations:
- Decision **D5**: `bufferDeviceAddress` (`VK_KHR_buffer_device_address` / Vulkan 1.3) cannot be exposed because a GPU virtual pointer in one app's shader could read or corrupt another app's buffers allocated on the same `VkDevice` address space.
- Issue **`#23` (`FOLLOW-UPS.md` #2)**: device-local allocations (`VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT`) returned from a shared `VkDevice`'s driver allocator can expose stale VRAM pages freed by another app's session.
- **Cross-app GPU contention**: even with S2.6 preventing indefinite deadlocks, a heavy shader from App A on a shared `VkQueue` competes directly inside one driver command ring with App B.

### 7.1 Per-UID `VkDevice` Pool Design
- Inside `qiv_gpu_worker.exe`, maintain a `VkDevicePool` keyed by `principal.is_system() ? kSystemDeviceKey : principal.uid`:
  - **1 shared system `VkDevice`** for system services (`uid % 100000 < 10000`: SurfaceFlinger, SystemUI, HWC3).
  - **Up to `K = 16` concurrent per-app-uid `VkDevice`s**, created lazily on the uid's first Vulkan session, each with its own `VkQueue` and `VulkanSyncThread` (or a shared epoll/WaitForMultipleObjects fence thread multiplexing up to 64 fences).
  - **Idle eviction:** when a uid's active Vulkan session count drops to 0 and all retired handles for that `VkDevice` finish, keep the `VkDevice` warm for 15 s (covering fast activity relaunches) and destroy it under LRU pressure or idle timeout.
- **Swapchain / ColorBuffer interop across devices:** ColorBuffer textures exported via DXGI NT handles (`VK_KHR_external_memory_win32` + `VK_KHR_win32_keyed_mutex`) already import cleanly into any `VkDevice` on the same `AdapterLuid`. No change to the guest token protocol is needed.
- **Pipeline cache sharing:** Each per-uid `VkDevice` loads an immutable read-only snapshot of the host `vk_pipeline_cache.bin` (or its own uid-scoped cache file to prevent cross-app shader cache side channels — uid-scoped caches are preferred for strict isolation).

### 7.2 Resource Cost
- **Memory overhead per active `VkDevice`:** typically **5–30 MiB** of host RAM + small WDDM context/page-table VRAM (~2–8 MiB), depending on NVIDIA/AMD/Intel driver internals. With 3–6 foreground/recent Vulkan apps active simultaneously, overhead is ~30–150 MiB total (well within desktop/laptop budgets; bounded by the `K = 16` cap + idle eviction).
- **Creation latency:** `vkCreateDevice` takes ~5–25 ms on cold app start, amortized across the app's lifetime (zero per-frame overhead).
- **What it unlocks:**
  1. **WDDM per-context GPU virtual address isolation:** each `VkDevice` has its own GPU virtual address space and WDDM zeroes newly allocated VRAM pages across contexts — closing the device-local memory cross-app stale data residual (`#23` / `FOLLOW-UPS.md` #2).
  2. **Safe `bufferDeviceAddress`:** a malicious shader using BDA can only address GPU VA space belonging to its own app uid's `VkDevice` (and the GPU process sandbox contains any driver bug).
  3. **Honest Vulkan 1.3 (`sku_vk13`):** once `bufferDeviceAddress` (and any remaining 1.3 mandatory features such as `subgroupSizeControl` / `computeFullSubgroups` / `inlineUniformBlock` update-after-bind where required by `dEQP-VK.info.device_mandatory_features`) are backed and verified under `S6.1` dEQP-VK, `highest_fully_backed_api()` can lift the D5 1.2 cap and emit `vk13`.

---

## 8. Residuals Owned by This Design

Phase 7A.5 deliberately leaves three security/isolation residuals that cannot be eliminated cheaply or completely inside the in-process shared-device decoder. This design owns all three:

| Residual | Origin | Current Mitigation (Phase 7A.5) | Closure under GPU Process + Per-UID `VkDevice` |
|---|---|---|---|
| **Indirect draw / dispatch parameters** (`vkCmdDrawIndirect`, `vkCmdDrawIndexedIndirect`, `vkCmdDispatchIndirect`, `vkCmdDrawIndirectCount`) | `S2.5`, `FOLLOW-UPS.md` #14 | Indirect buffer byte-range bounds validated on CPU; `robustBufferAccess` enabled on host `VkDevice`; GPU-resident vertex/index/instance counts cannot be read on CPU without stalling | Contained within sandboxed `qiv_gpu_worker.exe` and the app uid's isolated `VkDevice` GPU VA space; TDR/device-lost restarts only the worker, never compromises the VMM |
| **Device-local memory contents** (`VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` without `HOST_VISIBLE`) | `S2.2`, `#23`, `FOLLOW-UPS.md` #2 | Host-visible memory is zeroed & flushed before guest visibility; device-local allocations cannot be `vkMapMemory`-zeroed | Per-uid `VkDevice` gives each app its own WDDM GPU memory context (OS zeroes pages across contexts), or explicit `vkCmdFillBuffer`/`vkCmdClearColorImage` clear-on-first-use inside the worker if sharing a device |
| **Any waived VUID in `WAIVED_VUIDS.txt`** | `S2.9` | `guest/tests/fuzz_corpus/vk_wire/WAIVED_VUIDS.txt` starts **empty** (0 waivers); every proposed waiver requires an explicit safety rationale and owner approval | Any owner-approved non-memory-corrupting VUID waiver remains strictly bounded by the Low-IL GPU process sandbox |

---

## 9. Cost Estimate and Pre-Implementation Guardrails

### 9.1 Estimated Effort (7 Stories — Dedicated Future Phase)

| Story | Scope | Est. Size |
|---|---|---|
| **G1** | `AsgAperture` per-slot anonymous pagefile sections (`VirtualAlloc2` placeholders + `CreateFileMappingW` + `MapViewOfFile3`) + unit/WHPX tests | M |
| **G2** | Private VMM ↔ GPU worker control pipe, handle duplication (`section`, `wake_event`, DXGI NT), and IRQ/sync notification protocol | M |
| **G3** | `qiv_gpu_worker.exe` binary hosting `AngleBackend`, `VulkanBackend`, `RenderThread`, and `TextureTranscoder` (unsandboxed first, full D16 HW parity) | L |
| **G4** | Triple-buffered read-only DXGI NT handle frame hand-off into `FramePresenter` / `D3D11Compositor` (preserving 0 readbacks & S2.7 non-blocking rule) | M |
| **G5** | Windows sandbox (`CreateRestrictedToken`, Low IL, Job object, mitigations, brokered shader cache) + sandbox escape/denial tests | M |
| **G6** | Worker crash detection, `QIV_ASG_CTX_STATE_ERROR` unwind, restart with circuit breaker, and live kill-worker recovery HW gate | M |
| **G7** | Per-uid `VkDevicePool` (`K = 16`, idle eviction), `bufferDeviceAddress`, device-local isolation test (`#23`), and honest `vk13` SKU lift (D5) | L |

### 9.2 What MUST NOT Be Built Before the GPU Process Exists

To prevent architectural drift that would inflate G1–G7:

1. **No new in-process dependencies on graphics internals:** code under `host/vmm/`, `host/app/`, `host/devices/`, and `host/shell/` must **never** take pointers, references, or locks on `VulkanResourceTable`, `VulkanWireDecoder`, `VulkanRetireQueue`, `VulkanSyncThread`, or `AngleBackend`'s internal object maps. All interaction must remain behind `RenderSessionFactory` (`IAsgContextHandler`), `QivAsgDevice`, `FramePresenter`, and serializable control/telemetry DTOs.
2. **No guest RAM pointers in graphics backends:** `VulkanBackend`, `VulkanWireDecoder`, and `AngleBackend` must never receive `SlabAllocator*` or raw guest RAM pointers; all guest data enters strictly through the 4 MiB ASG slot view.
3. **No `bufferDeviceAddress` or Vulkan 1.3 advertisement on a shared `VkDevice`:** `GuestVkBacking::buffer_device_address` stays `false` and `highest_fully_backed_api()` stays capped at `VK_API_VERSION_1_2` (`sku_vk12`) until G7 lands per-uid `VkDevice` isolation (D5).
4. **No host-side synchronous compositor waits on app threads:** keep S2.7's non-blocking contract intact so G4's cross-process DXGI triple-buffer hand-off is a clean drop-in.
