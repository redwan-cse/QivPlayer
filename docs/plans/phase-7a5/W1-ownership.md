<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# W1: Ownership and quotas

**Branch:** `feat/phase-7a5-w1-ownership`. **Issues:** #8, #13, #22, #25. **Touches guest:** yes.

Read section 3 of the design first. This wave changes four interfaces at once: the ASG control ring,
the renderControl entries, the gralloc handle and the Vulkan wire. They must land together.

### S1.1 ASG ABI v2: uid on create, abort of a failed create (#13)

**Files:** Modify `common/include/qiv/abi/qiv_asg_abi.h`, `guest/kernel/drivers/qiv/qiv_asg.c`.
Test: `host/tests/test_abi_c11.c`, `host/tests/test_qiv_asg.cpp`.

**Why:** `qiv_asg_ioctl` sends only `task_tgid_nr(current)` in `req.arg0`. And it destroys an
orphaned context only when `qiv_asg_ctrl_rpc_locked` returns `-ERESTARTSYS` with a matching response.
On `-ETIMEDOUT`, `-EIO`, or a drain that timed out, the host may still create the context. Its slot
and its thread then stay until the VM stops.

**Do:**

- [ ] Header: set `QIV_ASG_VERSION` to `2u`. Add `QIV_ASG_CTRL_ABORT_CREATE 3u`. Document that
      `CREATE_CTX` carries the tgid in `arg0` and the uid in `arg1`, and that `ABORT_CREATE` carries
      the abandoned `req_id` in `arg0`. No struct changes size.
- [ ] Driver: fill `arg1` with the effective uid in the initial user namespace.
- [ ] Driver: after any failed create that reached the ring, send `ABORT_CREATE`. Control requests
      are handled in order, so the abort always follows the create it cancels. This replaces the
      special case for `-ERESTARTSYS`.
- [ ] Host: where the host waits for the guest driver to come up, report a clear "guest image ABI
      mismatch" when it never does. A black screen is not an error message.

**Example (kernel, not compiled):**

```c
#include <linux/cred.h>
#include <linux/uidgid.h>

static bool qiv_asg_create_rsp_ok(const struct QivAsgCtrlRsp *rsp)
{
	return rsp->status == 0u && rsp->ctx_id < QIV_ASG_MAX_CONTEXTS &&
	       rsp->slot_size == QIV_ASG_SLOT_SIZE &&
	       rsp->slot_gpa >= QIV_GPA_ASG_BASE &&
	       rsp->slot_gpa - QIV_GPA_ASG_BASE <= QIV_GPA_ASG_SIZE - rsp->slot_size;
}

	/* in QIV_ASG_IOCTL_CREATE_CTX */
	req.arg0 = (u64)task_tgid_nr(current);
	req.arg1 = (u64)from_kuid(&init_user_ns, current_euid());

	mutex_lock(&adev->ctrl_lock);
	ret = qiv_asg_ctrl_rpc_locked(adev, &req, &rsp, true);
	if ((ret != 0 || !qiv_asg_create_rsp_ok(&rsp)) && ret != -EAGAIN) {
		/* The request reached the ring, so the host may have made a context for it. */
		struct QivAsgCtrlReq areq;
		struct QivAsgCtrlRsp arsp;

		memset(&areq, 0, sizeof(areq));
		areq.opcode = QIV_ASG_CTRL_ABORT_CREATE;
		areq.arg0 = req.req_id;
		(void)qiv_asg_ctrl_rpc_locked(adev, &areq, &arsp, false);
	}
	mutex_unlock(&adev->ctrl_lock);
```

**Verify:** `bash guest/kernel/scripts/build_kernel.sh "$PWD/build/guest"` builds.
`bash tools/ci_linux_check.sh` passes. The behaviour test is in S1.2.

**Done when:** the driver sends the uid, every failed create is followed by an abort, and the header
says version 2.

### S1.2 Host principal and context quotas (#13)

**Files:** Modify `host/devices/qiv_asg.hpp`, `host/devices/qiv_asg.cpp`.
Test: `host/tests/test_qiv_asg.cpp`.

**Why:** `QivAsgDevice::handle_create_ctx` takes a slot for whoever asks until all 128 are gone.
`AsgContextChannel` carries only `owner_pid`.

**Do:**

- [ ] Failing tests first (below).
- [ ] Add `GuestPrincipal` and `AsgContextQuota`. Store the principal and the creating `req_id` in
      `ActiveContext`. Keep `owner_pid()` working for existing callers and add `principal()`.
- [ ] `handle_create_ctx`: reject a uid above 32 bits. Acquire quota before `allocate_slot()`.
      Release it on every early return and in `destroy_context_locked`. Answer a refused create with
      `EMFILE` (24).
- [ ] Add `handle_abort_create`: destroy the context whose creating `req_id` equals `req.arg0`, if
      there is one. Answer with status 0 either way.

**Example (not compiled):**

```cpp
struct GuestPrincipal {
    uint32_t uid = 0u;
    uint32_t tgid = 0u;
    // Android: uid = user * 100000 + app id. App ids below 10000 are system services.
    [[nodiscard]] constexpr bool is_system() const noexcept { return (uid % 100000u) < 10000u; }
};

class AsgContextQuota {
public:
    struct Limits {
        uint32_t total = QIV_ASG_MAX_CONTEXTS;
        uint32_t reserved_for_system = 32u;   // apps can never take these
        uint32_t per_app_uid = 16u;
    };
    explicit AsgContextQuota(Limits limits = {}) noexcept : limits_(limits) {}

    [[nodiscard]] bool try_acquire(const GuestPrincipal& who) {
        std::lock_guard lock(mutex_);
        if (system_used_ + app_used_ >= limits_.total) {
            return false;
        }
        if (who.is_system()) {
            ++system_used_;
            return true;
        }
        const auto it = per_uid_.find(who.uid);
        const uint32_t mine = (it != per_uid_.end()) ? it->second : 0u;
        if (mine >= limits_.per_app_uid ||
            app_used_ >= limits_.total - limits_.reserved_for_system) {
            return false;
        }
        per_uid_[who.uid] = mine + 1u;
        ++app_used_;
        return true;
    }
    void release(const GuestPrincipal& who) noexcept;   // mirror of try_acquire, erase empty uids

private:
    Limits limits_;
    std::mutex mutex_;
    uint32_t system_used_ = 0u;
    uint32_t app_used_ = 0u;
    std::unordered_map<uint32_t, uint32_t> per_uid_;
};

TEST_CASE("ASG context quota caps each app uid and keeps a system reserve", "[devices][asg][f8]") {
    AsgContextQuota q({.total = 8u, .reserved_for_system = 2u, .per_app_uid = 3u});
    const GuestPrincipal app_a{.uid = 10123u, .tgid = 500u};
    const GuestPrincipal app_b{.uid = 10124u, .tgid = 600u};
    const GuestPrincipal sf{.uid = 1000u, .tgid = 200u};
    for (int i = 0; i < 3; ++i) { REQUIRE(q.try_acquire(app_a)); }
    REQUIRE_FALSE(q.try_acquire(app_a));                 // own cap
    for (int i = 0; i < 3; ++i) { REQUIRE(q.try_acquire(app_b)); }
    REQUIRE_FALSE(q.try_acquire(GuestPrincipal{.uid = 10125u, .tgid = 700u}));   // app pool is full
    REQUIRE(q.try_acquire(sf));
    REQUIRE(q.try_acquire(sf));                          // the reserve was still there
    q.release(app_a);
    REQUIRE(q.try_acquire(app_a));
}
```

Add a device-level test that drives the control ring like the guest does: `CREATE_CTX`, then
`ABORT_CREATE` with the same `req_id`, and `active_context_count()` is back where it started.

**Verify:** `qiv_host_tests.exe "[devices][asg]"`. Expected: all pass, including the existing ones.

**Done when:** an app uid cannot take more than its share, the reserve holds, and an aborted create
leaves no slot behind.

### S1.3 Per-uid quotas for GL objects and Vulkan memory (#13)

**Files:** Modify `host/gfx/angle_backend.hpp`, `host/gfx/angle_backend.cpp` (`ProcessResourceGroup`,
`acquire_process_group_locked`, `create_color_buffer`, and the other three `alloc_handle_locked()`
call sites), `host/gfx/render_thread.cpp`, `host/gfx/vulkan_resource_table.hpp` and `.cpp`
(`VulkanSessionRegistry::try_reserve_memory`), the place that builds a decoder session.
Test: `host/tests/test_angle_backend.cpp`, `host/tests/test_vulkan_backend.cpp`.

**Why:** the caps are global. `kMaxColorBuffers` and its siblings count the whole guest, and the
Vulkan budget is 2 GiB per session against 4 GiB for the process, so two sessions of one app can take
everything.

**Do:**

- [ ] Carry the `GuestPrincipal` from the ASG channel into the process group and into the Vulkan
      session.
- [ ] Count ColorBuffers, window surfaces, GL contexts and EGL images per uid, with the limits in
      the design. Release the count where the object is finally released, not where it is closed.
- [ ] ColorBuffers are created by the gralloc allocator for other processes. Charge the uid the
      allocator names, but only when the caller is a system principal.
- [ ] Add a per-uid ceiling to `VulkanSessionRegistry` next to the process-wide one.
- [ ] Refused allocations return the error the path already uses for "out of resources". They do
      not end the session.

**Example (not compiled):**

```cpp
// Who pays for a ColorBuffer: the caller, unless a system caller (the allocator HAL)
// names the app it is allocating for.
[[nodiscard]] constexpr uint32_t charge_uid(const GuestPrincipal& caller, uint32_t on_behalf_uid) noexcept {
    return (caller.is_system() && on_behalf_uid != 0u) ? on_behalf_uid : caller.uid;
}

struct UidUsage {
    uint32_t color_buffers = 0u;
    uint32_t window_surfaces = 0u;
    uint32_t gl_contexts = 0u;
    uint32_t images = 0u;
};
```

**Verify:** `qiv_host_tests.exe "[gfx][angle][f8],[gfx][vulkan][f8]"`. The tests: app A reaches its
ColorBuffer cap while app B and a system principal still create one. A non-system caller that names
another uid is charged itself. Two Vulkan sessions of one uid cannot exceed the uid ceiling.

**Done when:** every global cap has a per-uid cap under it, with a test each.

### S1.4 ColorBuffer capability token on the host (#8)

**Files:** Create `host/gfx/color_buffer_token.hpp`. Modify `host/gfx/angle_backend.hpp` and `.cpp`
(`ColorBufferObj`, `create_color_buffer`, `open_color_buffer`), `host/gfx/render_thread.cpp`
(`rt_rcOpenColorBuffer` and the create entry), `common/gfx_proto/renderControl_qiv.in` and its
attribute file if there is one. Regenerate with `tools/gen_gfx_codecs.ps1` and
`tools/gen_packet_validator.py`. Test: `host/tests/test_angle_backend.cpp`,
`host/tests/test_gfx_codecs.cpp`.

**Why:** `AngleBackend::alloc_handle_locked` hands out consecutive integers, and
`AngleBackend::open_color_buffer(uint32_t)` checks nothing about the caller. `rt_rcOpenColorBuffer`
then adds the id to the group's `held_color_buffers`, which is the only thing the read, update and
post entries check.

**Do:**

- [ ] Failing test first: a second process group opens a ColorBuffer without the token, and with a
      token that differs in one bit. Both must fail. Today both succeed.
- [ ] Mint 16 random bytes per ColorBuffer. Fail the create if the random source fails.
- [ ] New entries: `rcCreateColorBufferQiv` (returns the id, writes the token, takes
      `onBehalfUid`), `rcOpenColorBufferQiv` (takes the id and the token).
- [ ] `open_color_buffer` takes the token and compares it before it touches `pending_adopt`,
      `ref_count` or the zero-ref resurrection.
- [ ] `rt_rcOpenColorBuffer` (the old entry) always fails and counts the attempt.
- [ ] Three failed opens end the session through the path the render thread already uses for a
      malformed packet. A ColorBuffer that does not exist is not a failed open in this sense.
- [ ] Add `authorize_color_buffer(id, token)` for the Vulkan decoder: same comparison, no reference
      change.
- [ ] Search host logging for anything that prints handle contents. The token is never logged.

**Example (not compiled):**

```cpp
// host/gfx/color_buffer_token.hpp
struct ColorBufferToken {
    std::array<uint8_t, 16> bytes{};
};

[[nodiscard]] inline bool mint_color_buffer_token(ColorBufferToken& out) noexcept {
#ifdef _WIN32
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out.bytes.data(),
                                          static_cast<ULONG>(out.bytes.size()),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
#else
    return getrandom(out.bytes.data(), out.bytes.size(), 0) ==
           static_cast<ssize_t>(out.bytes.size());
#endif
}

[[nodiscard]] inline bool token_equal(const ColorBufferToken& a, const ColorBufferToken& b) noexcept {
    uint8_t diff = 0u;
    for (size_t i = 0; i < a.bytes.size(); ++i) {
        diff = static_cast<uint8_t>(diff | (a.bytes[i] ^ b.bytes[i]));
    }
    return diff == 0u;   // no early exit: time does not depend on where they differ
}

// AngleBackend::open_color_buffer, first lines after the lookup
if (!token_equal(it->second.token, token)) {
    return -13;   // EACCES, before any state change
}
```

```text
# common/gfx_proto/renderControl_qiv.in (shape only: follow the neighbouring entries)
GL_ENTRY(uint32_t, rcCreateColorBufferQiv, uint32_t width, uint32_t height, uint32_t internalFormat, uint32_t onBehalfUid, void* token, uint32_t tokenBytes)
GL_ENTRY(int32_t, rcOpenColorBufferQiv, uint32_t colorBuffer, const void* token, uint32_t tokenBytes)
```

**Verify:** `qiv_host_tests.exe "[gfx][angle][f3],[gfx][codec]"`. Expected: the new tests pass, the
generated validator accepts the two new entries and rejects a wrong `tokenBytes`.

**Done when:** no code path opens a ColorBuffer without the token, and the old entry cannot succeed.

### S1.5 Token in the gralloc handle and every guest open site (#8)

**Files:** Modify `guest/android/hardware/qiv/gralloc/qiv_gralloc_handle.h`, `allocator.cpp`,
`mapper.cpp`, `guest/android/hardware/qiv/gl/egl_android.cpp` (two open sites, through
`gralloc_host_handle_from_anwb`), `guest/android/hardware/qiv/hwc3/composer.cpp`, and any other
caller that `grep -rn rcOpenColorBuffer guest/` finds. Test: `host/tests/test_android_hal_logic.cpp`.

**Why:** the handle carries only `host_handle`. The token has to travel with the buffer, and binder
already delivers the handle's ints to exactly the processes that receive the buffer.

**Do:**

- [ ] Failing host-side test first: a handle with 8 ints is rejected, and so is a handle with an
      all-zero token.
- [ ] `QivGrallocHandle`: add `uint32_t cb_token[4]` after `usage_hi`. Set
      `QIV_GRALLOC_HANDLE_NUM_INTS` to 12. Extend `qiv_gralloc_handle_init` and
      `qiv_gralloc_handle_is_valid`.
- [ ] Allocator: call `rcCreateColorBufferQiv`, pass the binder calling uid
      (`AIBinder_getCallingUid()`) as `onBehalfUid`, store the token in the handle. The existing
      `memcpy` from `&qh.magic` copies `num_ints` words, so it picks the token up once the struct
      and the count agree. Check that.
- [ ] Every open site reads the token from the handle and calls `rcOpenColorBufferQiv`.
- [ ] Mapper dump and metadata paths must not expose the token. No `ALOG` prints it.

**Example (not compiled):**

```c
#define QIV_GRALLOC_HANDLE_NUM_INTS 12

typedef struct QivGrallocHandle {
    int32_t version;
    int32_t num_fds;
    int32_t num_ints;
    int32_t shadow_fd;
    uint32_t magic;
    uint32_t host_handle;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
    uint32_t usage_lo;
    uint32_t usage_hi;
    uint32_t cb_token[4];   /* 128-bit capability from the host. Never log it. */
} QivGrallocHandle;
```

**Verify:** `qiv_host_tests.exe "[hal][gralloc]"` and `bash tools/ci_linux_check.sh` (it builds the
guest GLES libraries). The on-device proof is S1.8.

**Done when:** no guest code calls the old open entry, and a handle without a token is invalid.

### S1.6 Vulkan bind requires the token (#22)

**Files:** Modify the Vulkan wire definition behind `tools/gen_vk_codecs.py` and
`QIV_VK_WIRE_PROTOCOL_VERSION`, `host/gfx/vulkan_wire_decoder.cpp`
(`handle_bind_android_color_buffer`), the bind call site in
`guest/android/hardware/qiv/vulkan/vulkan_qiv_icd.cpp`, the handshake bytes in the seeds inside
`tools/ci_linux_check.sh`, and `guest/tests/fuzz_vulkan_wire.cpp` if it embeds the version.
Test: `host/tests/test_vulkan_backend.cpp`.

**Why:** the handler reads `angle_cb_id`, `guest_vk_format`, `guest_usage` and `reserved`, asks
`get_color_buffer_dimensions`, and binds. Any session can bind, overwrite and stall any ColorBuffer.

**Do:**

- [ ] Failing test first: a bind for a live ColorBuffer with a wrong token must fail and poison the
      session.
- [ ] Add the 16 token bytes to the bind payload. Bump the wire protocol version and regenerate.
      Update the fuzz seeds in the same commit.
- [ ] Decoder: call `authorize_color_buffer` after the dimension lookup. A wrong token on a live
      buffer marks a protocol violation.
- [ ] A ColorBuffer that no longer exists is a resize race. Return `VK_ERROR_OUT_OF_DATE_KHR` for it
      and add that code to `is_benign_vk_result` in this story, so the session is not poisoned.
      S2.1 extends that list later.
- [ ] ICD: read the token from the native buffer's gralloc handle at the bind call site.

**Example (not compiled):**

```cpp
ColorBufferToken token{};
if (!reader.read_pod(angle_cb_id) || !reader.read_pod(guest_vk_format) ||
    !reader.read_pod(guest_usage) || !reader.read_pod(reserved) ||
    !reader.read_pod(token.bytes) || !reader.at_end()) {
    return make_reply(VK_ERROR_INITIALIZATION_FAILED, serial);
}
// ... existing service and dimension checks ...
if (!svc.angle_backend->authorize_color_buffer(angle_cb_id, token)) {
    table.mark_protocol_violation();          // a wrong token is not a recoverable error
    return make_reply(VK_ERROR_INVALID_EXTERNAL_HANDLE, serial);
}
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][n1]"` and `bash tools/ci_linux_check.sh`. Expected:
the fuzzer still starts from a valid handshake, and the new tests pass.

**Done when:** a session can bind only buffers it was given.

### S1.7 Vulkan bind is deduplicated and budgeted (#25)

**Files:** Modify `host/gfx/vulkan_wire_decoder.cpp` (`handle_bind_android_color_buffer`),
`host/gfx/vulkan_resource_table.hpp` and `.cpp` (`SwapchainBindingInfo`, `set_swapchain_binding`,
`retire_swapchain_image`). Test: `host/tests/test_vulkan_backend.cpp`,
`guest/tests/fuzz_vulkan_wire.cpp`.

**Why:** every bind creates a shared texture, an image and imported memory. The handler checks
`can_allocate_image()` and reserves two handles, but bytes are charged only in
`handle_allocate_memory`. At 1080p one session can hold tens of gigabytes before the handle cap
stops it.

**Do:**

- [ ] Put the admission decision in a pure function, so it can be tested on Linux and Windows with
      the mock dispatch. The Win32 part of the handler then only acts on its verdict.
- [ ] One binding per session and ColorBuffer. A repeat bind returns the reply of the first one.
- [ ] At most 64 bindings per session.
- [ ] Charge `width * height * 4` bytes to the session, the uid and the process-wide budget before
      creating anything. Store the charge in `SwapchainBindingInfo` and give it back in
      `retire_swapchain_image`. Every failure path after the charge gives it back.
- [ ] Fuzz harness: assert that the byte counters are zero after `destroy_all()`.

**Example (not compiled):**

```cpp
struct BindAdmission {
    enum class Kind { UseExisting, Admit, Refuse } kind = Kind::Refuse;
    uint64_t existing_image_id = 0ULL;
    uint64_t charge_bytes = 0ULL;
    VkResult refuse_with = VK_ERROR_OUT_OF_DEVICE_MEMORY;
};

[[nodiscard]] BindAdmission admit_color_buffer_bind(
    const VulkanResourceTable& table, uint32_t angle_cb_id, uint32_t width, uint32_t height) noexcept {
    if (const uint64_t id = table.swapchain_image_for_color_buffer(angle_cb_id); id != 0ULL) {
        return {.kind = BindAdmission::Kind::UseExisting, .existing_image_id = id};
    }
    if (table.swapchain_binding_count() >= kMaxSwapchainBindingsPerSession) {
        return {};
    }
    const uint64_t bytes = uint64_t{width} * uint64_t{height} * 4ULL;   // RGBA8, one level
    if (!table.can_allocate_memory(bytes, /*host_visible=*/false)) {
        return {};
    }
    return {.kind = BindAdmission::Kind::Admit, .charge_bytes = bytes};
}
```

**Verify:** `qiv_host_tests.exe "[gfx][vulkan][n2]"`: 1000 binds of one ColorBuffer leave one binding
and unchanged counters, and a bind past the budget returns `VK_ERROR_OUT_OF_DEVICE_MEMORY`.
`bash tools/ci_linux_check.sh`: the fuzzer's counter assertion holds.

**Done when:** the bind path cannot allocate outside the budget.

### S1.8 W1 gate: image rebuild, two-uid hardware tests (#8, #13, #22)

**Files:** Create tests tagged `[phase7a5][hw][ownership]` (a new `host/tests/test_phase7a5_hw.cpp`,
following `test_phase7a_hw.cpp`). Extend the test APKs under `guest/tests/` with a probe mode.

**Do:**

- [ ] Rebuild the kernel and the development image from the wave head. Record the image hashes.
- [ ] Test 1: app A draws. App B (a different package, so a different uid) is told A's ColorBuffer
      ids and tries the old open, the new open with a zero token, read, update, post, and a Vulkan
      bind. All fail. A's frame is unchanged.
- [ ] Test 2: an app loops `CREATE_CTX` until it is refused. It is refused at its quota. During the
      loop the compositor's frame counter keeps rising and a second app can still create a context.
- [ ] Test 3: boot the new host with the previous image, if one is kept. It must fail closed with
      the ABI mismatch message. If no previous image is available, mark this "not run".
- [ ] Run the three existing hardware gates. They must stay inside the project limits.
- [ ] The negative tests cause SELinux or host denials on purpose. Count denials before and after,
      and expect exactly the ones the test caused.

**Verify (D16 W1 gate set: 3 core gates + wave-touched graphics/ASG/HWC3/ColorBuffer gates):**

```powershell
$env:QIV_REQUIRE_PHASE7A_HW = '1'
$env:QIV_REQUIRE_PHASE5_GAMING = '1'
$env:QIV_REQUIRE_PHASE6H_HW = '1'
$env:QIV_REQUIRE_PHASE4_AOSP = '1'
$env:QIV_REQUIRE_PHASE6B_RELIABILITY = '1'
$env:QIV_REQUIRE_PHASE6F_HW = '1'
$env:QIV_REQUIRE_PHASE6G_HW = '1'
foreach ($filter in '[phase7a5][hw][ownership]', '[phase7a][hw]', '[phase5][hw]', '[phase6h][gpu][hw]', '[phase4][aosp][hw]', '[phase6b][hw]', '[phase6f][gpu_text][hw]', '[phase6g][tabs][hw]') {
    $slug = ($filter -replace '[^A-Za-z0-9]+', '_').Trim('_')
    .\build\clang-cl-relwithdebinfo\host\tests\qiv_host_tests.exe $filter -r console -r "junit::out=$env:TEMP\qiv-hw-$slug.xml"
}
```
Verify each JUnit report has `tests > 0`, `failures == 0`, `errors == 0` and `skipped == 0` (per the master plan command block).

**Done when:** the wave gate in the master plan passes on the wave head, the draft pull request has
the evidence table, and you have stopped for the owner.
