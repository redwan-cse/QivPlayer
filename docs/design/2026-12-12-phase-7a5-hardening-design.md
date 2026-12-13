<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Phase 7A.5 Hardening: Design

**Status:** proposed. The owner approves it by editing `docs/plans/phase-7a5/DECISIONS.md`.
**Base:** `main` at `cb568c0f04fef7a87c4fb558fdb1fd4acf8cdc09`.
**Issues:** #6 #7 #8 #9 #10 #11 #12 #13 #14 #15 #16 #17 #18 #19 #20 #22 #23 #24 #25.
**Plan:** `docs/plans/2026-12-12-phase-7a5-hardening.md`.

## 1. Goal and non-goals

Goal: make the Phase 7A feature set safe to put in front of users. Concretely, close the 19 audit
issues with tests that would have caught them, and leave one ABI that Phase 7B can build on.

Non-goals, each with a draft follow-up in `docs/plans/phase-7a5/FOLLOW-UPS.md`:

- Building the GPU process. 7A.5 only designs the boundary.
- IPv6 in the NAT, microphone capture, real sync-fence file descriptors.
- 32-bit ARM translation (Phase 7B) and the app-compatibility backlog.

## 2. Threat model

| Actor | What it can do | What 7A.5 promises |
|---|---|---|
| T1: untrusted app in the guest | Open `/dev/qiv_asg`, put any bytes on its own rings, run any shader | It cannot read or write another app's frames. It cannot starve other apps of graphics. It cannot corrupt host memory through the checks this project owns |
| T2: compromised guest kernel | Forge any uid, speak for every app | Host process memory safety still holds. Isolation between apps inside the guest is lost, because the kernel is the identity oracle |
| T3: another process of the same Windows user | Connect to the loopback ADB port, set environment variables, plant files | It cannot make QivPlayer load a DLL through the environment or a writable path. It cannot hold the ADB port without the ADB key |
| T4: network peer | Send packets to the host, be reached by the guest | It cannot inject UDP replies into a flow it is not part of. The guest cannot reach services on the host's own addresses |
| T5: supply chain | Move a tag on an Action, swap a download | Inputs are pinned by hash and recorded with each build |

Limit stated plainly: a bug in the host GPU driver that is reachable with valid Vulkan stays in the
VMM process until the GPU process exists. The validation oracle in section 5 shrinks that surface. It
does not remove it.

## 3. Ownership: one root cause behind #8, #13, #22 and #25

Today graphics resources are global. A ColorBuffer is a small integer that any context can open, and
caps are counted for the whole guest. The design gives every context an owner and every shared buffer
a capability.

```
app process --ioctl CREATE_CTX--> qiv_asg (guest kernel) --ctrl ring: tgid, uid--> QivAsgDevice
                                                                |
                                         GuestPrincipal{uid, tgid} stored on the context
                                                                |
allocator HAL --rcCreateColorBufferQiv(on_behalf_uid)--> AngleBackend: mint token, charge the uid
      |
      |  token rides inside the gralloc native_handle, so binder delivers it only to
      |  processes that legitimately receive the buffer
      v
app, SurfaceFlinger, HWC --rcOpenColorBufferQiv(id, token)--> verify, then held_color_buffers
Vulkan ICD --QIV_BIND_ANDROID_COLOR_BUFFER(id, token)--> authorize, charge bytes, one binding
```

### 3.1 Principal (D3)

`qiv_asg.c` already sends `task_tgid_nr(current)` in `arg0` of `CREATE_CTX`. It will also send the
effective uid in `arg1`. The host stores both as `GuestPrincipal` on the context. A uid whose app id
(`uid % 100000`) is below 10000 is a system service. Everything else is an app.

The same story fixes the slot leak. Today only the `-ERESTARTSYS` path destroys a context whose
create response the driver did not consume. A timeout, an I/O error or a failed drain leaves a host
slot and a host thread behind. The driver will send `ABORT_CREATE(req_id)` after any failed create
that reached the ring. The host handles control requests in order, so the abort always arrives after
the create it cancels.

### 3.2 Quotas

| Resource | Per app uid | Reserved for system | Total |
|---|---|---|---|
| ASG contexts | 16 | 32 | 128 (existing) |
| ColorBuffers | 512 | 1024 | 4096 (existing) |
| Window surfaces | 64 | 256 | 1024 (existing) |
| GL contexts | 64 | 128 | 512 (existing) |
| EGL images | 512 | 1024 | 4096 (existing) |
| Vulkan memory | 2 GiB | 512 MiB | 4 GiB (existing) |
| Vulkan ColorBuffer bindings | 64 per session | | |

The numbers are starting points. Each has a test. Change one only with a trace from a real app.

ColorBuffers are created by the gralloc allocator service, not by the app. The allocator passes the
binder calling uid as `on_behalf_uid`. The host honours that field only from a system principal.

### 3.3 ColorBuffer token (D4)

The host mints 128 random bits per ColorBuffer and returns them once, to the creating session. The
allocator stores them in four new ints of `QivGrallocHandle`. Opening a buffer, through GLES or
through Vulkan, requires the id and the token. The old `rcOpenColorBuffer` entry always fails.

- The check runs before any state change in `open_color_buffer`, including the pending-adopt and
  zero-ref resurrection paths.
- Comparison is constant time. Three failed opens end the session.
- A bind or open for a ColorBuffer that no longer exists is a normal race during resize. It returns a
  recoverable error and does not end the session.
- The token is never logged, by host or guest.

### 3.4 Vulkan bind (#22, #25)

`handle_bind_android_color_buffer` gets the same token check. It keeps one binding per session and
ColorBuffer, so a repeat bind returns the existing image. It charges `width * height * 4` bytes to
the session, the uid and the process-wide budget, and gives them back when the binding is retired.

## 4. Lifetimes (#6)

`VulkanSyncThread` already gives every submission a serial and exposes `completed_serial()`. The
table already revalidates everything a command buffer recorded before it is submitted
(`recorded_resources_live`). Two rules finish the job.

**L1, objects that stand alone** (buffer, image, views, sampler, framebuffer, render pass, pipeline,
layouts, memory, semaphore, fence, event, query pool). At submit, every recorded object is stamped
with the submit's serial. On destroy or free, the guest id disappears at once. If the stamp is newer
than `completed_serial()`, the native handle goes on the session's retire queue. Otherwise it is
destroyed now.

**L2, pools and what they own** (command buffer, command pool, descriptor set, descriptor pool). A
reset, free or destroy while a child is in flight waits on the session thread, up to 2 seconds, for
the child's serial. A conforming app never waits. On timeout the session is poisoned and the native
objects are left for teardown.

The retire queue is drained on the session thread, at the top of every packet and at teardown. It is
not drained on the sync thread: the table's reference counts and quota credits are session state,
and pool-owned objects need the same external synchronisation as the session's own calls. The queue
is bounded. Quota credits return only after the native destroy.

## 5. Command state and the oracle (#6, #7)

The replay checks ranges but tracks no draw-time state. 7A.5 adds a small per-command-buffer state
record: inside a render pass or not, bound pipeline and layout per bind point, index buffer bound,
vertex bindings bound. Draws and dispatches are refused without it. Descriptor set binds are checked
against the pipeline layout by layout definition, not by object identity, because apps legally
create identical layouts more than once. Push constants are checked byte range by byte range against
the layout's ranges.

Semaphores get signal state. A binary wait with no signal queued is refused. A timeline wait for a
value nothing has promised yet is parked in the session, not sent to the driver. This matters because
all sessions share one `VkQueue`: a submission that waits forever stalls every app.

Hand-written valid-usage checks do not converge. The convergence mechanism is an oracle: a second
fuzz harness runs the real decoder against Mesa lavapipe with `VK_LAYER_KHRONOS_validation`, and
aborts on any validation error. Every abort means the decoder forwarded something invalid to a
driver. That list, driven to zero and kept at zero nightly, is the definition of done for #6. A validation
error may be waived only in a reviewed list, one line per VUID with the reason it cannot corrupt
host memory. The list starts empty and the owner approves every line. Seeds
come from recorded real sessions, so the fuzzer starts deep inside valid sequences.

## 6. Present path (#14)

Rule: the compositor never waits for an app. The app's own session thread waits for its copy in the
release handler. If that wait times out, the ticket is settled as failed, a late copy is ignored, and
the frame is dropped. `post_color_buffer`, SurfaceFlinger's `resolve_egl_image` /
`try_resolve_egl_image`, `read_color_buffer` and `update_color_buffer` only ask for the copy state
and never wait. On `Pending` or `Failed`, `post_color_buffer` drops the frame (counted once),
SurfaceFlinger `resolve_egl_image` returns `nullptr` (counted once, matching the merged regression
test), `read_color_buffer` returns the last complete contents without waiting or fails as today, and
`update_color_buffer` supersedes the pending ticket and proceeds.

## 7. Capability honesty (#9)

The guest reports `min(host version, highest version whose mandatory features are all backed)`.

| Version | Mandatory feature | State at the base commit | 7A.5 |
|---|---|---|---|
| 1.2 | `separateDepthStencilLayouts` | masked | back it |
| 1.2 | `subgroupBroadcastDynamicId` | no bit on the wire | add the bit and pass it through |
| 1.3 | `subgroupSizeControl`, `computeFullSubgroups` | masked | optional, not needed for 1.2 |
| 1.3 | `bufferDeviceAddress` | no bit on the wire | withheld on purpose (D5) |

D5: 1.3 requires `bufferDeviceAddress`, which lets a shader dereference raw GPU addresses. All guest
apps share one host device, so one app could read another's buffers. 1.3 comes back with the GPU
process or one device per app. Features promoted in 1.3 stay available as extensions where backed.

The kernel command line carries the SKU: `androidboot.product.vendor.sku=vk12|vk11|angle`. `vk13` is
reserved and is not passed in this phase. Each
Vulkan SKU directory holds the matching version file. `dEQP-VK.info.device_mandatory_features` is the
test for the table. Driver identity is neutral by default: `driverName` is `QivPlayer`, and a
hardware vendor's driver ID is reported only under an opt-in identity preset (D6, D9).

## 8. Guest image (#10, #11, #12, #16, #17, part of #19)

| Flavour | Lunch target | Keys | Test APKs | Use |
|---|---|---|---|---|
| Development | `qivplayer_x86_64-bp4a-userdebug` | AOSP test keys | yes | daily work, gates that need root |
| Shipping | `qivplayer_x86_64-bp4a-user` | owner's keys through `sign_target_files_apks` | no | anything a user receives |

- The init patch stops rewriting `userdebug` to `user` and `test-keys` to `release-keys`. The shipping
  image is what it says it is. Tests assert the truth for the flavour they run on.
- `/dev/qiv_audio` is for `audioserver` and the audio HAL. Apps go through AudioFlinger.
- A declared feature needs evidence: a HAL that implements it and a command that shows it.
- The kernel gets KASLR, stack protector, hardened usercopy, FORTIFY, slab hardening. The tarball is
  checked against a pinned hash.
- The hot-PC profile cache moves from a world-writable directory into each app's private directory.
- Identity presets and the Play Store flow become an explicit opt-in. The default identity is neutral.

## 9. Host platform (#15, #18, #20)

- NAT: the host's own addresses join the blocked set and are refreshed on address change. Flows are
  evicted oldest-idle first. New TCP connections have a rate budget. UDP sockets are connected, so the
  stack drops replies from the wrong source. DNS uses the host's resolver. The loopback test knob
  exists only in test builds.
- ADB: a client is protected from takeover only after the guest's `adbd` has authenticated it. A
  client that sends stream commands before that is dropped.
- Workers marked `noexcept` catch at the thread boundary and take the device down, not the VMM.
- ANGLE: release builds load it from the exe folder only, with a search path limited to that folder
  and System32. The packager fails when a pinned DLL is missing or its hash differs.

## 10. Process and supply chain (#7, #19)

- Required checks must report on every pull request, including documentation-only ones.
- Nightly: the fast fuzzer and the oracle fuzzer on a hosted runner with a cached corpus and a
  coverage report. The hardware gates run from a scheduled task on the workstation, which posts a
  commit status. Nothing on the workstation accepts work from GitHub (D7). A fuzz finding is never
  published: the crash files and the fuzzer output are encrypted to the owner's key (D14).
- Actions are pinned by commit. Downloaded tools are checked against a hash. Fetched sources are
  pinned by commit.
- Every image build writes a manifest: repository commit, pinned AOSP manifest hash, lunch target,
  certificate fingerprints, image hashes and the ABI versions in section 11. The host refuses to boot
  an image whose ABI versions it does not speak.

## 11. ABI changes

| Interface | Change | Version | A mismatched pair |
|---|---|---|---|
| ASG control ring | `CREATE_CTX` carries the uid in `arg1`. New opcode `ABORT_CREATE` | `QIV_ASG_VERSION` 1 to 2 | Guest driver refuses to register. Host reports an image ABI mismatch |
| renderControl | New `rcCreateColorBufferQiv` and `rcOpenColorBufferQiv`. `rcOpenColorBuffer` always fails | Regenerated. Add a version query if none exists | Old guest cannot open buffers. Fails closed |
| Gralloc handle | 12 ints, adds the token | `num_ints` | Handle validation rejects the old size |
| Vulkan wire | Bind carries the token. New feature bit | `QIV_VK_WIRE_PROTOCOL_VERSION` and opcode hash | Handshake reports 0 devices (existing behaviour) |
| Kernel command line | SKU values `vk11`, `vk12`, `angle` (`vk13` reserved) | none | An unknown SKU declares no Vulkan feature |

All of these land in W1 and W2, so Phase 7B starts on a fixed ABI.

## 12. Alternatives that were rejected

- **Random 32-bit ColorBuffer ids instead of a token.** With 4096 live buffers a guesser needs about a
  million tries. That is minutes.
- **Owner uid with explicit grants.** Android moves buffers between processes constantly. Every
  transfer would need a grant call. The token travels with the handle for free.
- **Destroying retired objects on the sync thread.** The table's bookkeeping is session state, and
  pool-owned objects need external synchronisation with the session thread.
- **Swapping native handles when a pending command buffer is reset.** More code than a bounded wait,
  for a case a conforming app never reaches.
- **Reporting 1.3 with `bufferDeviceAddress`.** Cross-app read on a shared device.
- **A self-hosted runner for hardware gates.** A public repository can route a pull request's code to
  it.
- **Keeping the build-tag rewrite.** The AOSP test keys are public, and the rewrite tells apps and
  users something untrue.

## 13. Exit gate

The phase is done when all of this is true on one commit:

1. Every row in `docs/plans/phase-7a5/ISSUE-MAP.md` has its boxes ticked with evidence.
2. CI and CodeQL are green. The oracle fuzzer has met its budget with no open finding.
3. The hardware gates pass on the development image, and the shipping image passes every gate that
   does not need root.
4. `dEQP-VK.info.*` and `dEQP-VK.api.smoke.*` pass, and three real Vulkan apps render.
5. No AOSP test certificate is left in the shipping image.
6. The follow-up issues are filed by the owner.
