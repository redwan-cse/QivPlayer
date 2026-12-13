<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Follow-ups that Phase 7A.5 defers on purpose

Draft issue text. The owner files these. The agent does not create issues in bulk.

1. **GPU process and one device per app.** Move the Vulkan decoder, replay, tables and the host
   driver out of the VMM process. Give each app uid its own `VkDevice`. This unlocks an honest
   Vulkan 1.3 (`bufferDeviceAddress`) and closes the device-local memory question from #23. Start
   from the design written in S2.10.
2. **Device-local memory is not cleared between apps.** Images and device-local buffers can show
   stale contents from another session on the shared device. Decide between clear-on-first-use and
   one device per app (item 1).
3. **IPv6 in the NAT.** The guest kernel has IPv6 and the NAT drops it. Needs its own egress policy.
4. **DNS over TCP to the built-in resolver address.** Large answers need it.
5. **Microphone capture.** `android.hardware.microphone` is marked unavailable until a capture path
   exists.
6. **Real sync fences.** A guest sync-file driver would let the compositor latch on a fence and
   remove the app-side wait in the release handler.
7. **Register a QivPlayer driver ID with Khronos** (decision D6).
8. **Code-signing certificate** (decision D12).
9. **Full dEQP must-pass in the nightly**, beyond the subset in S6.1.
10. **Loader support for KASLR**, only if S3.3 finds that the direct-boot path cannot relocate.
11. **Two days of triage on the flagship-app backlog** before Phase 7B starts.
12. **Per-app network accounting.** The NAT sees packets, not uids, so S4.2 can only promise that a
    new flow always gets a slot. Fairness per app needs the guest kernel to tag flows.
13. **Restart of a failed device worker.** After S4.6 a worker that hits an exception takes its
    device down until the VM restarts.
14. **Indirect draw parameters.** They are read by the GPU and cannot be checked in the decoder
    (S2.5). The GPU process is the answer (item 1).
15. **Local Windows 11 `clang-cl-asan` startup crash (LLVM 19.1.5).** On the development workstation
    (Windows 11 x64), `clang-cl-asan` builds compile and link cleanly, but executing
    `build/clang-cl-asan/host/tests/qiv_host_tests.exe` aborts before `main()` with
    `interception_win: unhandled instruction at 0x7fffaa844a40`. Per decision D15, Windows ASan is
    verified via the hosted `Windows x64 ASan & Clang-Tidy` CI job (`windows-2022`) and Linux
    ASan+UBSan runs locally in WSL2 (`tools/ci_linux_check.sh`). Re-evaluate when upgrading the
    local LLVM toolchain past 19.1.5.
