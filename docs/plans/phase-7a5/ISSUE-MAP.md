<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Issue map: what closes each of the 19 issues

An issue is closed by the owner, or by `Closes #N` in a wave pull request, only when every box in its
row is ticked and the evidence is in `PROGRESS.md`. "Reduced" is not "closed".

| Issue | Finding | Stories | Close when |
|---|---|---|---|
| #6 | F1 Vulkan decoder trusts the guest | S2.3 S2.4 S2.5 S2.6 S2.9 S2.10 S5.1 S6.3 | [x] in-flight destroys are deferred [x] pool rule enforced [x] draw-time and layout checks in place [x] no unsatisfiable wait reaches the shared queue [x] oracle fuzz budget met with 0 open findings (`PROOF.md` S6.3: `f4dfd54`, `8.41` CPU-h oracle `50.0M` units + `0.54` CPU-h fast `33.8M` units, `106` fixed / `0` open / `0` waived, `73.75%`/`71.11%` coverage) [x] GPU process design merged and its follow-up filed |
| #7 | F2 CI and gates | S0.3 S2.9 S5.1 S5.2 | [x] required checks report on documentation-only PRs [ ] nightly fuzz keeps its corpus and publishes coverage [x] a finding is never published in clear [ ] nightly hardware status on `main` for 7 nights, or the owner waives it |
| #8 | F3 ColorBuffers readable by any app | S1.4 S1.5 S1.8 | [x] unit test: open fails without the token [x] hardware test: a second uid cannot open, read, update or post |
| #9 | F4 Vulkan 1.3 over-reported | S0.4 S2.8 S6.1 S6.2 | [x] reported version equals the highest fully backed [x] `pm list features` matches the SKU [x] `dEQP-VK.info.device_mandatory_features` passes (`PROOF.md` S6.1: `f4dfd54`, `17` Pass / `2` NotSupported / `0` Fail + `6/6` smoke Pass) [x] three real apps render (`PROOF.md` S6.2: Sascha Willems `gears`, Godot `4.8-stable` Material Testers, Khronos `Vulkan-Samples` Sponza — 60 s PASS, `0` stderr, co-app unaffected) [x] driver identity is neutral by default |
| #10 | F5 userdebug with test keys | S3.5a S3.5b S3.7 S5.4 | [ ] `user` image built and signed with the owner's keys [ ] no AOSP test certificate in it [x] the build-tag rewrite is gone [x] no test APK in it [x] gates that need no root pass on it |
| #11 | F6 identities and Play flow | S3.6 | [x] legal read recorded by the owner [x] the chosen policy is implemented and documented |
| #12 | F7 audio node open to apps | S3.1 S3.7 | [x] node is 0660 for the audio stack [x] an app's open is denied [x] playback through AudioFlinger works |
| #13 | F8 graphics exhaustion, slot leak | S1.1 S1.2 S1.3 S1.8 | [x] an app hits its own quota while another app still works [x] a failed create leaves the host slot count unchanged |
| #14 | F9 compositor stall | S2.7 S2.11 S0.4 | [x] a pending or failed copy never blocks the consumer [x] a 2 second stall in one client does not slow another [x] device-removed path tested |
| #15 | F10 ANGLE loading | S4.7 S6.4 | [x] release build ignores `QIV_ANGLE_DIR` and the DevDrive path [x] packager fails without pinned ANGLE [x] package renders on a clean Windows machine (`PROOF.md` S6.4: `5906407` unsigned Release zip `14/14` SHA-256 verified, isolated `%TEMP%` extraction with `QIV_ANGLE_DIR` unset & `PATH` restricted to `System32` booted `aosp16-w6-dev` on bundled ANGLE DLLs, `sku=angle`, `0` stderr) |
| #16 | F11 kernel hardening | S3.3 S3.7 | [x] final `.config` shows the options [x] build fails on a tampered tarball [x] boot gate passes with KASLR on, or the loader limit is documented with a follow-up |
| #17 | F13 feature flags | S3.2 S3.7 | [x] `pm list features` equals the checked-in list [x] CI fails on a feature without evidence |
| #18 | F12 NAT gaps | S4.1 S4.2 S4.3 S4.4 | [x] 1000 flows from one app do not block another [x] a UDP reply from the wrong source is dropped [x] the host's own address is refused [x] DNS works when 1.1.1.1 is unreachable [x] IPv6 follow-up filed |
| #19 | F15 supply chain | S3.4 S5.3 S5.4 | [x] every Action pinned by commit [x] Gitleaks download checked [x] image and package manifests written [x] no world-writable hot-PC profile cache directory *(Note: GitHub Issue #19 stays open via `Refs #19` until project-controlled Digitalis fork mirror, release image attestation, and `D12` Authenticode signing are either completed or explicitly deferred by the owner)* |
| #20 | F14 ADB slot, noexcept workers | S4.5 S4.6 | [x] an unauthenticated stalled client cannot keep the slot [x] an allocation failure closes the session, not the process |
| #22 | N1 Vulkan bind has no ownership check | S1.6 S1.8 | [x] bind without the token fails and ends the session [x] a vanished buffer is a recoverable error |
| #23 | N3 host-visible memory not zeroed | S2.2 | [x] lavapipe test: a second session reads zeros [x] device-local memory recorded in the GPU process design |
| #24 | N4 COMPILE_REQUIRED poisons | S2.1 | [x] the status does not poison [x] the next packet succeeds |
| #25 | N2 bind outside the budget | S1.7 | [x] 1000 binds give one binding and unchanged counters [x] bind past the budget is refused [x] counters return to zero after teardown |
