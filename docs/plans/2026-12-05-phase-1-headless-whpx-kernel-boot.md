# Phase 1: Headless WHPX Kernel Boot Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Implement QivPlayer's custom C++20 WHPX microVM (`host/vmm/`) — partition setup with in-hypervisor `x2APIC`, 64 MiB chunked slab allocator with true `MEM_DECOMMIT` shrink, minimal COM1 16550A UART + virtual IOAPIC, minimal ACPI MADT, 64-bit Linux Boot Protocol loader, and multi-vCPU synchronized-TSC run loop — booting the Phase 0 stripped Linux 6.1 LTS kernel to BusyBox `/bin/sh` in **<1.0 second** with **<1.0%** idle host CPU.

**Architecture:** Clean layered VMM library (`qiv_vmm`) depending only on `qiv_abi`, Win32, `WinHvPlatform.lib`, and `WinHvEmulation.lib` (no D3D11/ImGui coupling), integrated into `qivplayer.exe --headless`. All GPA regions match Section 5.2 of the architecture spec verbatim so Phases 2–6 drop directly onto the same memory map and IOAPIC/IRQ wiring.

**Tech Stack:** C++20 (`clang-cl 19.1.5` + Ninja), Windows 11 SDK `10.0.26100.0` (`WinHvPlatform.h`, `WinHvPlatformDefs.h`, `WinHvEmulation.h`, `WinHvPlatform.lib`, `WinHvEmulation.lib`), Catch2 v3, Phase 0 `build/guest/bzImage` + `build/guest/initramfs.cpio.gz`.

**Spec:** [2026-12-05-qivplayer-architecture-design.md](../design/2026-12-05-qivplayer-architecture-design.md)

## Global Constraints

- `WHvPartitionPropertyCodeLocalApicEmulationMode` (`WHvX64LocalApicEmulationModeX2Apic`, falling back to `WHvX64LocalApicEmulationModeXApic`) MUST be configured *before* `WHvSetupPartition`.
- `WHvPartitionPropertyCodeExtendedVmExits::X64CpuidExit` MUST remain `0` (prefer static `WHvPartitionPropertyCodeCpuidResultList2` / `SyntheticProcessorFeaturesBanks` over runtime CPUID exits).
- Guest RAM MUST use 64 MiB (`QIV_SLAB_SIZE`) slabs inside a single upfront `VirtualAlloc(..., MEM_RESERVE, PAGE_NOACCESS)` reservation; shrinking MUST confirm zero active host references, call `WHvUnmapGpaRange`, and then `VirtualFree(slabPtr, 64 MiB, MEM_DECOMMIT)` — never `MEM_RESET` alone.
- Multi-vCPU TSC synchronization MUST use `WHvSuspendPartitionTime` + identical initial `WHvX64RegisterTsc` across all vCPUs; secondary vCPUs MUST have `WHvRegisterInternalActivityState` set to `StartupSuspend = 1, HaltSuspend = 0`.
- Guest vCPU 0 boot state MUST include a valid 64-bit TSS in `TR` (`SegmentType = 0xB`, `Present = 1`, `NonSystemSegment = 0`) and usable flat 64-bit `CS=0x10` (`Long = 1, Default = 0`), `DS=ES=SS=FS=GS=0x18`, `CR0`, `CR3`, `CR4`, `EFER`, `GDTR`, `RSI = 0x7000`, `RIP = load_addr + 0x200`, `RFLAGS = 0x2` (IF=0).
- Phase 1 exit gate: headless boot to BusyBox `/bin/sh` (`QIV_PHASE1_READY`) in **<1.0 s**, all configured vCPUs online (`nproc`), **<1.0%** idle host CPU over 5 seconds, and **0** `WHvRunVpExitReasonX64Halt` userspace exits.

## Review Focus

- **Intel VT-x / WHPX `WHvRunVpExitReasonInvalidVpRegisterValue` on first `WHvRunVirtualProcessor`:** Forgetting valid `TR` attributes, leaving `CS.Default=1` alongside `CS.Long=1`, or misaligning `CR3` causes immediate VM-entry rejection; pin register invariants with unit tests and a minimal 64-bit guest machine-code smoke test before loading Linux.
- **Unmapped/benign legacy x86 port & MSR probes during Linux boot:** Linux probes legacy ports (e.g., `0x80` delay port, `0x61`, `0xCF8`/`0xCFC` PCI, `0x70`/`0x71` CMOS) and optional MSRs; unhandled I/O must safely return `0xFF` on reads and no-op on writes, and `WHvPartitionPropertyCodeUnimplementedMsrAction = WHvMsrActionIgnoreWriteReadZero` prevents spurious `#GP` panics.
- **Slab decommit race condition:** Unmapping a 64 MiB slab while a host device thread holds a raw pointer causes an access violation; `SlabAllocator` must enforce per-slab atomic reference counts (`SlabLease` RAII guard) and refuse decommit while `refcount > 0`.
- **SMP AP wake-up & low-memory trampoline overlap:** Secondary vCPUs wake via INIT-SIPI targeting a low-memory (<640 KiB) real-mode trampoline allocated by Linux; E820 must leave usable RAM below `0x9FC00` free (not overlapped by ACPI tables or kernel payload).
- **Clean cancellation & thread join without deadlock:** Calling `Vm::request_stop()` while vCPU threads are sleeping in-hypervisor inside `HLT` must invoke `WHvCancelRunVirtualProcessor` on every vCPU, wake COM1 stdin reader, and join all threads cleanly within 500 ms.

---

## File Structure

| File | Responsibility |
|---|---|
| `host/vmm/CMakeLists.txt` | Static library `qiv_vmm` linking `qiv_abi`, `WinHvPlatform.lib`, `WinHvEmulation.lib` |
| `host/vmm/whpx_partition.hpp`, `host/vmm/whpx_partition.cpp` | Capability query, WHPX partition creation, x2APIC/CPUID/Hyper-V frequency enlightenments, trigger & doorbell helpers |
| `host/vmm/slab_allocator.hpp`, `host/vmm/slab_allocator.cpp` | 64 MiB `MEM_RESERVE` / `MEM_COMMIT` / `WHvMapGpaRange` / ref-counted `WHvUnmapGpaRange` + `MEM_DECOMMIT` + `WHvAdviseGpaRangeCodePin` |
| `host/vmm/serial_uart.hpp`, `host/vmm/serial_uart.cpp` | 16550A COM1 (`0x3F8..0x3FF`) emulation with TX callback, thread-safe RX FIFO, and IRQ line callback |
| `host/vmm/ioapic.hpp`, `host/vmm/ioapic.cpp` | Minimal 24-pin virtual IOAPIC (`0xFEC0_0000`) translating GSI assertions into `WHvRequestInterrupt` / `WHvCreateTrigger` edge interrupts |
| `host/vmm/io_bus.hpp`, `host/vmm/io_bus.cpp` | `WinHvEmulation` (`WHvEmulatorCreateEmulator`) wrapper routing I/O ports and MMIO accesses to registered handlers |
| `host/vmm/acpi_tables.hpp`, `host/vmm/acpi_tables.cpp` | Builds checksummed RSDP, XSDT, HW-reduced FADT, and MADT (LAPIC/x2APIC + IOAPIC) at GPA `0x000E_0000` |
| `host/vmm/linux_boot_loader.hpp`, `host/vmm/linux_boot_loader.cpp` | Parses x86_64 `bzImage`, loads kernel + `initramfs`, builds GDT+TSS, 4-level 2 MiB identity page tables, `boot_params`, E820, cmdline |
| `host/vmm/vcpu.hpp`, `host/vmm/vcpu.cpp` | vCPU creation, 64-bit Long Mode / AP `StartupSuspend` register init, per-vCPU `WHvRunVirtualProcessor` loop, exit counters |
| `host/vmm/vm.hpp`, `host/vmm/vm.cpp` | Top-level `Vm` orchestrator owning partition, slabs, UART, IOAPIC, boot loader, synchronized TSC, and clean cancellation |
| `host/app/headless_runner.hpp`, `host/app/headless_runner.cpp` | CLI headless boot runner (`--headless --kernel ... --initramfs ...`), interactive Windows console bridge, timing & idle CPU stats |
| `host/tests/test_whpx_partition.cpp` | Partition capabilities, x2APIC + frequency enlightenments, and minimal 64-bit guest execution test (`OUT 0x3F8` + `HLT`) |
| `host/tests/test_slab_allocator.cpp` | Slab commit/decommit `PrivateUsage` delta verification and active-`SlabLease` decommit refusal test |
| `host/tests/test_uart_and_acpi.cpp` | 16550A TX/RX/LSR/IER tests, IOAPIC redirection tests, and ACPI checksum + MADT entry validation |
| `host/tests/test_phase1_boot.cpp` | End-to-end automated Linux 6.1 LTS boot gate (`<1.0 s`, `nproc`, `<1.0%` idle CPU, `0` HLT exits, clean shutdown) |

---

### Task 1: WHPX Capability Probe & Partition Lifecycle

**Files:**
- Create: `host/vmm/CMakeLists.txt`
- Create: `host/vmm/whpx_partition.hpp`
- Create: `host/vmm/whpx_partition.cpp`
- Modify: `CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_whpx_partition.cpp`

**Interfaces:**
- Consumes: `<WinHvPlatform.h>`, `WinHvPlatform.lib`.
- Produces (`namespace qiv::vmm`):
  - `struct PartitionConfig { uint32_t vcpu_count = 2; uint64_t tsc_frequency_hz = 0; uint64_t apic_frequency_hz = 200'000'000ULL; };`
  - `struct PlatformCapabilities { bool hypervisor_present; bool x2apic_supported; bool synthetic_features_supported; bool pin_gpa_supported; uint64_t tsc_frequency_hz; };`
  - `std::expected<PlatformCapabilities, std::string> query_whpx_capabilities();`
  - `class WhpxPartition` (move-only RAII wrapper over `WHV_PARTITION_HANDLE`):
    - `static std::expected<WhpxPartition, std::string> create(const PartitionConfig& cfg);`
    - `WHV_PARTITION_HANDLE handle() const noexcept;`
    - `uint32_t vcpu_count() const noexcept;`
    - `WHV_X64_LOCAL_APIC_EMULATION_MODE apic_mode() const noexcept;`
    - `HRESULT map_gpa(void* host_ptr, uint64_t gpa, uint64_t size, WHV_MAP_GPA_RANGE_FLAGS flags) const noexcept;`
    - `HRESULT unmap_gpa(uint64_t gpa, uint64_t size) const noexcept;`
    - `HRESULT request_interrupt(uint32_t apic_id, uint32_t vector, bool level_triggered = false) const noexcept;`
    - `std::expected<std::pair<WHV_TRIGGER_HANDLE, HANDLE>, std::string> create_interrupt_trigger(uint32_t apic_id, uint32_t vector) const;`
    - `std::expected<WHV_NOTIFICATION_PORT_HANDLE, std::string> create_doorbell(uint64_t gpa, uint32_t value_size, HANDLE event_handle) const;`

- [ ] **Step 1: Write the failing WHPX partition & capabilities tests**

Create `host/tests/test_whpx_partition.cpp` asserting:
1. `query_whpx_capabilities()` succeeds with `hypervisor_present == true` and `tsc_frequency_hz > 0`.
2. `WhpxPartition::create({.vcpu_count = 2})` succeeds with `apic_mode() == WHvX64LocalApicEmulationModeX2Apic` (or `XApic` fallback).
3. `create_interrupt_trigger(0, 0x40)` returns valid trigger + Win32 event handles; `create_doorbell(QIV_GPA_DOORBELL_BASE, 4, evt)` succeeds and cleans up cleanly on partition destruction.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `whpx_partition.hpp`.

- [ ] **Step 3: Implement `WhpxPartition`**

Follow the exact 6-step WHPX sequence:
1. Query `WHvCapabilityCodeHypervisorPresent`, `WHvCapabilityCodeFeatures`, `WHvCapabilityCodeProcessorClockFrequency`, and `WHvCapabilityCodeProcessorFeaturesBanks` (`BanksCount = 2`, fallback `WHvCapabilityCodeProcessorFeatures`).
2. `WHvCreatePartition`, set `ProcessorCount`, set `LocalApicEmulationMode = WHvX64LocalApicEmulationModeX2Apic` (fallback `XApic`), set `ExtendedVmExits` (`X64CpuidExit = 0`, `X64MsrExit = 0`), set `UnimplementedMsrAction = WHvMsrActionIgnoreWriteReadZero`.
3. Enable `WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks` (`HypervisorPresent = 1, Hv1 = 1, AccessFrequencyRegs = 1, AccessPartitionReferenceCounter = 1, AccessPartitionReferenceTsc = 1, AccessVpIndex = 1`) plus `ProcessorClockFrequency` & `InterruptClockFrequency` so Linux reads exact TSC/APIC frequencies with zero calibration delay.
4. Set per-VP `WHvPartitionPropertyCodeCpuidResultList2` entries for Leaf `0x1` (`ECX |= X2APIC | HYPERVISOR`, `EBX[31:24] = vpIndex`, `EBX[23:16] = vcpuCount`) so SMP topology is accurate without runtime CPUID exits.
5. Call `WHvSetupPartition`.

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add CMakeLists.txt host/vmm/CMakeLists.txt host/vmm/whpx_partition.hpp host/vmm/whpx_partition.cpp host/tests/CMakeLists.txt host/tests/test_whpx_partition.cpp
git commit -m "feat(vmm): implement WHPX partition lifecycle with x2APIC and frequency enlightenments"
```

---

### Task 2: 64 MiB Chunked Guest Slab Allocator (`MEM_RESERVE` + `MEM_DECOMMIT`)

**Files:**
- Create: `host/vmm/slab_allocator.hpp`
- Create: `host/vmm/slab_allocator.cpp`
- Modify: `host/vmm/CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_slab_allocator.cpp`

**Interfaces:**
- Consumes: `WhpxPartition`, `QIV_SLAB_SIZE` (`64 MiB`), `qiv::shell::query_process_memory` (in tests).
- Produces (`namespace qiv::vmm`):
  - `class SlabLease` (RAII move-only guard decrementing slab's atomic refcount on destruction; exposes `uint8_t* data()`, `size_t size()`).
  - `class SlabAllocator`:
    - `static std::expected<SlabAllocator, std::string> create(const WhpxPartition& partition, uint64_t max_guest_ram_bytes);`
    - `std::expected<void, std::string> commit_slab(size_t slab_index);` (`VirtualAlloc(MEM_COMMIT)` + `WHvMapGpaRange(R|W|X)`)
    - `std::expected<void, std::string> decommit_slab(size_t slab_index);` (fails with error if `refcount > 0`, else `WHvUnmapGpaRange` + `VirtualFree(MEM_DECOMMIT)`)
    - `std::expected<void, std::string> commit_initial_ram(uint64_t initial_bytes);`
    - `std::expected<void, std::string> advise_pin_committed(bool pin);` (`WHvAdviseGpaRangeCodePopulate` + `Pin` / `Unpin`)
    - `std::optional<SlabLease> acquire_gpa_range(uint64_t gpa, size_t len) noexcept;`
    - `bool write_gpa(uint64_t gpa, std::span<const std::byte> src) noexcept;`
    - `bool read_gpa(uint64_t gpa, std::span<std::byte> dst) noexcept;`
    - `size_t committed_slab_count() const noexcept;`, `uint64_t committed_bytes() const noexcept;`

- [ ] **Step 1: Write the failing slab commit/decommit and refcount tests**

Create `host/tests/test_slab_allocator.cpp` asserting:
1. Creating `SlabAllocator` with `max_guest_ram_bytes = 2 GiB` increases `PrivateUsage` commit charge by `< 4 MiB` (verifies pure `MEM_RESERVE`).
2. `commit_slab(0)` and `commit_slab(1)` increase `PrivateUsage` by `>= 120 MiB` (2 × 64 MiB) and allow `write_gpa` / `read_gpa` round-trip.
3. Holding an active `SlabLease` on slab 1 causes `decommit_slab(1)` to return an error (Review Focus #3).
4. Dropping the `SlabLease` and calling `decommit_slab(1)` succeeds and drops `PrivateUsage` by `>= 60 MiB` immediately (proving true commit charge release via `WHvUnmapGpaRange` + `MEM_DECOMMIT`).
5. `advise_pin_committed(true)` followed by `advise_pin_committed(false)` succeeds on slab 0.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `slab_allocator.hpp`.

- [ ] **Step 3: Implement `SlabAllocator`**

Reserve `max_guest_ram_bytes` (aligned up to 64 MiB, splitting around the MMIO hole `0xC000_0000..0xFFFF_FFFF` so slabs 0..47 map `0x0000_0000..0xBFFF_FFFF` and slabs 48+ map `0x1_0000_0000+`). Maintain per-slab atomic state (`Uncommitted`, `Committed`, `Decommitting`) + atomic `refcount` so `acquire_gpa_range` and `decommit_slab` are race-free.

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS — exact 64 MiB commit charge increase and drop confirmed.

- [ ] **Step 5: Commit**

```powershell
git add host/vmm/CMakeLists.txt host/vmm/slab_allocator.hpp host/vmm/slab_allocator.cpp host/tests/CMakeLists.txt host/tests/test_slab_allocator.cpp
git commit -m "feat(vmm): implement 64MB chunked slab allocator with ref-counted WHvUnmap + MEM_DECOMMIT"
```

---

### Task 3: Minimal COM1 UART (`0x3F8`), Virtual IOAPIC (`0xFEC0_0000`), and I/O Bus

**Files:**
- Create: `host/vmm/serial_uart.hpp`, `host/vmm/serial_uart.cpp`
- Create: `host/vmm/ioapic.hpp`, `host/vmm/ioapic.cpp`
- Create: `host/vmm/io_bus.hpp`, `host/vmm/io_bus.cpp`
- Modify: `host/vmm/CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_uart_and_acpi.cpp`

**Interfaces:**
- Consumes: `WhpxPartition`, `<WinHvEmulation.h>`, `WinHvEmulation.lib`.
- Produces (`namespace qiv::vmm`):
  - `class SerialUart16550`:
    - `explicit SerialUart16550(std::function<void(uint8_t)> tx_cb, std::function<void()> irq_cb);`
    - `uint8_t read_port(uint16_t offset) noexcept;` (`0..7` relative to `0x3F8`)
    - `void write_port(uint16_t offset, uint8_t value) noexcept;`
    - `void enqueue_rx(std::span<const uint8_t> bytes);` (thread-safe; asserts IRQ 4 when `IER & 0x01`)
  - `class VirtualIoApic`:
    - `explicit VirtualIoApic(const WhpxPartition& partition);`
    - `uint32_t read_mmio(uint64_t offset) noexcept;` (`IOREGSEL=0x00`, `IOWIN=0x10`)
    - `void write_mmio(uint64_t offset, uint32_t value) noexcept;`
    - `void raise_gsi(uint8_t gsi) noexcept;` (if unmasked in redirection table, injects configured vector/destination via `WhpxPartition::request_interrupt`)
  - `class IoBus`:
    - Wraps `WHvEmulatorCreateEmulator` and handles `WHvRunVpExitReasonX64IoPortAccess` (`WHvEmulatorTryIoEmulation`) + `WHvRunVpExitReasonMemoryAccess` (`WHvEmulatorTryMmioEmulation`), dispatching `0x3F8..0x3FF` to `SerialUart16550`, `0xFEC0_0000..0xFEC0_0FFF` to `VirtualIoApic`, and safely ignoring benign legacy ports (`0x80`, `0x61`, `0xCF8..0xCFF`, `0x70..0x71`, returning `0xFF` on reads — Review Focus #2).

- [ ] **Step 1: Write the failing UART and IOAPIC unit tests**

Create `host/tests/test_uart_and_acpi.cpp` testing:
1. Writing `"OK\n"` to THR (`offset 0`) invokes `tx_cb` with `'O'`, `'K'`, `'\n'`; LSR (`offset 5`) reports `THRE | TEMT` (`0x60`) when idle.
2. Setting `DLAB` (`LCR |= 0x80`), writing DLL/DLM, clearing `DLAB`, enabling `IER = 0x01` (RDA), and calling `enqueue_rx("hi")` fires `irq_cb`, sets `LSR & 0x01`, and yields `'h'`, `'i'` on RBR reads.
3. Programming Virtual IOAPIC redirection entry `4` (unmasked, vector `0x34`, APIC ID `0`) via `IOREGSEL`/`IOWIN` reads back identically and dispatches vector `0x34` on `raise_gsi(4)`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing headers.

- [ ] **Step 3: Implement `SerialUart16550`, `VirtualIoApic`, and `IoBus`**

Keep `SerialUart16550` mutex-protected for RX/IER state, `VirtualIoApic` supporting 24 redirection entries (`IOAPICVER = (23 << 16) | 0x11`), and `IoBus` providing per-vCPU `WHV_EMULATOR_HANDLE` callbacks wiring `WHvGetVirtualProcessorRegisters`, `WHvSetVirtualProcessorRegisters`, and `WHvTranslateGva`.

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/vmm/CMakeLists.txt host/vmm/serial_uart.hpp host/vmm/serial_uart.cpp host/vmm/ioapic.hpp host/vmm/ioapic.cpp host/vmm/io_bus.hpp host/vmm/io_bus.cpp host/tests/CMakeLists.txt host/tests/test_uart_and_acpi.cpp
git commit -m "feat(vmm): add 16550A COM1 UART, minimal virtual IOAPIC, and WinHvEmulation I/O bus"
```

---

### Task 4: Minimal ACPI Tables (RSDP/XSDT/FADT/MADT) & 64-Bit Linux Boot Protocol Loader

**Files:**
- Create: `host/vmm/acpi_tables.hpp`, `host/vmm/acpi_tables.cpp`
- Create: `host/vmm/linux_boot_loader.hpp`, `host/vmm/linux_boot_loader.cpp`
- Modify: `host/vmm/CMakeLists.txt`
- Modify: `host/tests/test_uart_and_acpi.cpp`

**Interfaces:**
- Consumes: `SlabAllocator`, `qiv_bus_abi.h` GPA constants.
- Produces (`namespace qiv::vmm`):
  - `std::expected<uint64_t, std::string> write_minimal_acpi_tables(SlabAllocator& mem, uint32_t vcpu_count);` (writes RSDP v2 at `QIV_GPA_ACPI_RSDP = 0x000E_0000`, XSDT, FADT, and MADT with Local APIC entries `0..vcpu_count-1` + IOAPIC at `0xFEC0_0000` + IRQ 0→GSI 2 / IRQ 4→GSI 4 entries; returns RSDP GPA).
  - `struct LinuxBootConfig { std::filesystem::path bzimage_path; std::filesystem::path initramfs_path; std::string cmdline; uint32_t vcpu_count; uint64_t committed_ram_bytes; };`
  - `struct LinuxBootResult { uint64_t entry_rip; uint64_t boot_params_gpa; uint64_t cr3_gpa; uint64_t gdtr_base; uint16_t gdtr_limit; uint64_t kernel_load_gpa; };`
  - `std::expected<LinuxBootResult, std::string> load_linux_64bit(SlabAllocator& mem, const LinuxBootConfig& cfg);`

- [ ] **Step 1: Add failing ACPI checksum and Linux `setup_header` / page-table tests**

Extend `host/tests/test_uart_and_acpi.cpp` to assert:
1. `write_minimal_acpi_tables(mem, 4)` writes valid `"RSD PTR "` signature at `0x000E_0000`, 20-byte and 36-byte RSDP checksums equal `0`, XSDT/FADT/MADT table checksums equal `0`, and MADT contains exactly 4 Processor Local APIC entries (`APIC ID 0..3`) + 1 IOAPIC entry at `0xFEC0_0000`.
2. `load_linux_64bit` rejects a corrupt/truncated `bzImage` missing `"HdrS"` magic (`0x53726448` at offset `0x0202`) with a clear error.
3. On a valid synthetic `bzImage` (and on `build/guest/bzImage` if present), `load_linux_64bit` writes `boot_params` at `0x7000` with `acpi_rsdp_addr == 0x000E_0000`, E820 entries keeping low RAM below `0x9FC00` usable (Review Focus #4), 4-level identity page tables at `0x9000..0xEFFF` mapping `0..4 GiB` with 2 MiB Present+RW+PS pages (disjoint from `boot_params` at `0x7000` and `cmdline` at `0x8000`), and returns `entry_rip == kernel_load_gpa + 0x200` and `cr3_gpa == 0x9000`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `acpi_tables.hpp` / `linux_boot_loader.hpp`.

- [ ] **Step 3: Implement `acpi_tables` and `linux_boot_loader`**

Pin exact Linux x86 Boot Protocol constants:
- `setup_sects = img[0x01F1] ? img[0x01F1] : 4`, `payload_offset = (setup_sects + 1) * 512`.
- Verify magic `0x53726448` at `0x0202` and protocol version `>= 0x020C` at `0x0206`.
- Copy `setup_header` (`0x01F1` through `0x0202 + img[0x0201]`) into `boot_params` at `0x7000`.
- Set `type_of_loader = 0xFF`, `loadflags |= 0x81`, `heap_end_ptr = 0xFE00`, `cmd_line_ptr = QIV_GPA_CMDLINE (0x8000)`, `ramdisk_image = QIV_GPA_INITRAMFS (0x0400_0000)`, `ramdisk_size`, and `acpi_rsdp_addr = 0x000E_0000` (offset `0x0070`).
- Load kernel payload at `QIV_GPA_KERNEL_PREF = 0x0100_0000` (16 MiB) for relocatable kernels; set `entry_rip = kernel_load_gpa + 0x200`.
- Write minimal GDT at `QIV_GPA_GDT = 0x1000`: Null (`0x00`), Reserved (`0x08`), `__BOOT_CS` (`0x10`: 64-bit code `0x00AF9A000000FFFF`), `__BOOT_DS` (`0x18`: flat data `0x00CF92000000FFFF`), and 16-byte 64-bit Busy TSS descriptor (`0x20`/`0x28`) pointing to a zeroed 104-byte TSS at `0x1100`.
- Write 4-level identity page tables at `QIV_GPA_PAGE_TABLES = 0x9000` (6 contiguous pages, `0x9000..0xEFFF`): PML4 (`0x9000`) → PDPT (`0xA000`) → 4×PD (`0xB000`, `0xC000`, `0xD000`, `0xE000`), mapping 0..4 GiB with 2 MiB Present+RW+PS pages (completely disjoint from `boot_params` at `0x7000` and `cmdline` at `0x8000`, verified with `static_assert`!).

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/vmm/CMakeLists.txt host/vmm/acpi_tables.hpp host/vmm/acpi_tables.cpp host/vmm/linux_boot_loader.hpp host/vmm/linux_boot_loader.cpp host/tests/test_uart_and_acpi.cpp
git commit -m "feat(vmm): add minimal ACPI MADT builder and 64-bit Linux Boot Protocol loader"
```

---

### Task 5: Multi-vCPU Manager, Synchronized TSC & Run Loop

**Files:**
- Create: `host/vmm/vcpu.hpp`, `host/vmm/vcpu.cpp`
- Create: `host/vmm/vm.hpp`, `host/vmm/vm.cpp`
- Modify: `host/vmm/CMakeLists.txt`
- Modify: `host/tests/test_whpx_partition.cpp`

**Interfaces:**
- Consumes: `WhpxPartition`, `SlabAllocator`, `IoBus`, `SerialUart16550`, `VirtualIoApic`, `load_linux_64bit`.
- Produces (`namespace qiv::vmm`):
  - `struct VcpuExitStats { uint64_t io_exits; uint64_t mmio_exits; uint64_t halt_exits; uint64_t msr_exits; uint64_t cpuid_exits; uint64_t canceled_exits; uint64_t unhandled_exits; };`
  - `struct VmConfig { std::filesystem::path bzimage_path; std::filesystem::path initramfs_path; std::string cmdline; uint32_t vcpu_count = 2; uint64_t initial_ram_bytes = 256ULL << 20; uint64_t max_ram_bytes = 2ULL << 30; std::function<void(uint8_t)> serial_tx_cb; };`
  - `class Vm`:
    - `static std::expected<std::unique_ptr<Vm>, std::string> create_and_load(const VmConfig& cfg);`
    - `void start();` (spawns one native Win32 thread per vCPU executing `WHvRunVirtualProcessor`)
    - `void send_serial_input(std::span<const uint8_t> bytes);`
    - `void request_stop();` (sets stop flag + invokes `WHvCancelRunVirtualProcessor` on every vCPU)
    - `void join();` (joins all vCPU threads cleanly)
    - `VcpuExitStats aggregate_exit_stats() const noexcept;`

- [ ] **Step 1: Add failing minimal 64-bit guest execution test (Review Focus #1 & #5)**

Extend `host/tests/test_whpx_partition.cpp` with a self-contained 12-byte x86_64 guest payload loaded at `0x100000` (`mov dx, 0x3f8; mov al, 'Q'; out dx, al; cli; hlt; jmp $-2`):
1. Runs vCPU 0 in 64-bit Long Mode using the exact boot register initializer (`CR0`, `CR3`, `CR4`, `EFER`, `GDTR`, `CS=0x10`, `DS=ES=SS=FS=GS=0x18`, valid 64-bit `TR=0x20`, `LDTR` unusable).
2. Verifies COM1 receives `'Q'`.
3. Sleeps 100 ms while guest sits in `HLT`, verifies `halt_exits == 0` (proving in-hypervisor `HLT` wait works!), calls `request_stop()` + `join()`, and asserts join finishes in `< 200 ms` with `canceled_exits == 1`.

- [ ] **Step 2: Run test to verify it fails**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `vcpu.hpp` / `vm.hpp`.

- [ ] **Step 3: Implement `Vcpu` and `Vm`**

In `Vm::create_and_load`:
1. Create `WhpxPartition`, `SlabAllocator`, `SerialUart16550`, `VirtualIoApic`, `IoBus`, and call `load_linux_64bit`.
2. Create vCPUs `0..vcpu_count-1` via `WHvCreateVirtualProcessor`.
3. Call `WHvSuspendPartitionTime` (best-effort if supported), write `WHvX64RegisterTsc = 0` to every vCPU.
4. Initialize vCPU 0 64-bit Long Mode registers + valid 64-bit `TR`; initialize vCPUs `1..N-1` with `WHvRegisterInternalActivityState` (`StartupSuspend = 1, HaltSuspend = 0`).
5. In each vCPU run loop, dispatch `WHvRunVpExitReasonX64IoPortAccess`, `WHvRunVpExitReasonMemoryAccess`, `WHvRunVpExitReasonCanceled`, and log any unexpected exit (`UnrecoverableException`, `InvalidVpRegisterValue`) with `RIP` + exit context before cleanly stopping the VM.

- [ ] **Step 4: Run test to verify it passes**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS — `'Q'` captured from guest, `halt_exits == 0`, clean cancellation in `< 200 ms`.

- [ ] **Step 5: Commit**

```powershell
git add host/vmm/CMakeLists.txt host/vmm/vcpu.hpp host/vmm/vcpu.cpp host/vmm/vm.hpp host/vmm/vm.cpp host/tests/test_whpx_partition.cpp
git commit -m "feat(vmm): implement multi-vCPU WHPX runner with TSC sync and in-hypervisor HLT wait"
```

---

### Task 6: Headless CLI Runner & Phase 1 Full Linux 6.1 Boot Verification Gate

**Files:**
- Create: `host/app/headless_runner.hpp`
- Create: `host/app/headless_runner.cpp`
- Modify: `host/app/CMakeLists.txt`
- Modify: `host/app/main.cpp`
- Modify: `host/tests/CMakeLists.txt`
- Test: `host/tests/test_phase1_boot.cpp`

**Interfaces:**
- Consumes: `qiv::vmm::Vm`, Phase 0 `build/guest/bzImage` and `build/guest/initramfs.cpio.gz`.
- Produces:
  - CLI mode in `qivplayer.exe`:
    `qivplayer.exe --headless --kernel <path> --initramfs <path> [--vcpus 2] [--ram-mb 256] [--cmdline "..."]`
  - Default kernel command line: `console=ttyS0,115200 earlycon=uart8250,io,0x3f8 acpi=force panic=-1 quiet`
  - Automated Phase 1 integration test (`test_phase1_boot.cpp`) gated in CTest.

- [ ] **Step 1: Write the failing Phase 1 end-to-end Linux boot verification test**

Create `host/tests/test_phase1_boot.cpp` asserting:
1. Boots `build/guest/bzImage` + `build/guest/initramfs.cpio.gz` with `vcpu_count = 2`, `initial_ram_bytes = 256 MiB`.
2. Captures COM1 serial output until sentinel `"QIV_PHASE1_READY"` appears; asserts boot time `boot_ms < 1000.0` (**<1.0 s**).
3. Sends `"uname -r; nproc\n"` over COM1 RX; asserts output contains `"6.1."` and `"2"` (verifying SMP secondary vCPU INIT-SIPI bring-up!).
4. Lets the guest sit idle at the BusyBox shell prompt for **5.0 seconds**, measures host process CPU time delta via `GetProcessTimes` (`(kernel_delta + user_delta) / (wall_delta * logical_cpus)` AND single-core equivalent `(kernel_delta + user_delta) / wall_delta`), and asserts host CPU utilization **< 1.0%** and `aggregate_exit_stats().halt_exits == 0`.
5. Calls `request_stop()` + `join()` and asserts clean exit within 500 ms.

- [ ] **Step 2: Implement `headless_runner` and integrate CLI flags into `host/app/main.cpp`**

Wire Windows raw console input (`SetConsoleMode` disabling line-buffering/echo, reading keystrokes on a cancelable console thread, Ctrl+C / `Ctrl+]` cleanly triggering `Vm::request_stop()`), and print boot elapsed time + exit counters on shutdown.

- [ ] **Step 3: Build Release (`clang-cl-relwithdebinfo`) and run the complete Phase 1 Verification Gate**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo
.\tools\test.ps1 -Preset clang-cl-relwithdebinfo
```
Expected:
- All unit tests + `test_phase1_boot` PASS:
  - `boot_ms < 1000.0`
  - `uname -r` matches `6.1.*`, `nproc == 2`
  - Idle host CPU `< 1.0%` over 5 s
  - `halt_exits == 0`
  - Clean shutdown with zero leaked handles.

- [ ] **Step 4: Commit**

```powershell
git add host/app/CMakeLists.txt host/app/headless_runner.hpp host/app/headless_runner.cpp host/app/main.cpp host/tests/CMakeLists.txt host/tests/test_phase1_boot.cpp
git commit -m "feat(app): add headless WHPX boot runner and Phase 1 Linux 6.1 verification gate"
```
