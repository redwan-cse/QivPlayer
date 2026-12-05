# Phase 2: Paravirtualized Shmem Bus (`qiv_bus`), Storage (`qiv_blk`), & ADB (`qiv_adb`) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build QivPlayer's zero-PCI paravirtualized device bus (`qiv_bus`), overlapped async block storage (`qiv_blk`), and shared-memory ADB bridge (`qiv_adb` + `127.0.0.1:5555` host Winsock2 listener + guest `qiv_adbd` & AOSP transport adapter), passing EROFS/ext4 SHA-256 mounts and real Windows `adb connect` / `adb shell` / `adb logcat` / 100 MiB `adb push` with zero virtual NIC and **< 1.0%** idle host CPU.

**Architecture:** Fixed-GPA MMIO discovery page (`QIV_GPA_BUS_MMIO = 0xFE00_0000`) + unmapped doorbell page (`QIV_GPA_DOORBELL_BASE = 0xFE00_1000`, bound via `WHvCreateNotificationPort`) + host-mapped RW SPSC rings (`QIV_GPA_RINGS_BASE = 0xFE01_0000..0xFE3F_FFFF`) + persistent `WHvCreateTrigger` IRQ injection inside `VirtualIoApic` (GSIs 10..15 mapped 1:1 to Linux IRQs 10..15). Guest kernel drivers (`qiv_bus.c`, `qiv_blk.c`, `qiv_adb.c`) are compiled built-in (`obj-y`) into our stripped monolithic Linux 6.1 LTS `bzImage`, eliminating `.ko` module overhead and making `/dev/qiv_blk*` and `/dev/qiv_adb` available immediately at PID 1.

**Tech Stack:** C++23 (`clang-cl 19.1.5` + Ninja), C11 shared ABI headers (`common/include/qiv/abi/`), Windows 11 SDK (`WinHvPlatform.lib`, `WinHvEmulation.lib`, `Ws2_32.lib`, Win32 Overlapped I/O / IOCP), Catch2 v3, WSL2 Linux `6.1.193` LTS (`clang-21`/`lld-21`, `mkfs.erofs`, `mke2fs`), Windows Android Platform-Tools `adb.exe`.

**Spec:** [2026-12-05-qivplayer-architecture-design.md](../design/2026-12-05-qivplayer-architecture-design.md)

## Global Constraints

- Host ADB TCP listener MUST bind strictly to `127.0.0.1` (`INADDR_LOOPBACK`, default port `5555`) — NEVER `0.0.0.0` (Architectural Pitfall #8).
- Shared ABI headers in `common/include/qiv/abi/` MUST remain strict C11-compatible and dual-licensed `PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`; Linux kernel drivers in `guest/kernel/drivers/qiv/` MUST be `GPL-2.0-only`.
- Idle host device worker threads MUST sleep on Win32 synchronization handles (`WaitForMultipleObjects` / `GetQueuedCompletionStatus` with `host_sleeping == 1` + `WHvNotificationPortTypeDoorbell`) at **< 1.0%** idle host CPU — NEVER spin-poll rings (Architectural Pitfall #5).
- Host block DMA into guest RAM MUST acquire a `SlabLease` covering `[guest_gpa, guest_gpa + length)` for the full lifetime of each overlapped `ReadFile`/`WriteFile`, guaranteeing zero UAF if a slab decommit races with in-flight I/O.
- Guest kernel remains zero-PCI (`# CONFIG_PCI is not set`), zero-module (`# CONFIG_MODULES is not set`), and zero-virtual-NIC (`lo` only).
- Phase 2 exit gate: guest mounts EROFS RO (`/dev/qiv_blk0`) and ext4 RW (`/dev/qiv_blk1`) with SHA-256 verification; real `adb connect 127.0.0.1:5555`, `adb shell`, `adb logcat -d`, and **100 MiB `adb push`** pass with SHA-256 integrity; port `5555` verified bound exclusively to `127.0.0.1`; idle host CPU stays **< 1.0%** over 5 s with `0` HLT exits.

## Review Focus

- **Lost wakeup race between guest doorbell and host `host_sleeping = 1`:** If host sets `host_sleeping = 1` without a `seq_cst` fence before re-checking `readable_bytes() == 0`, or guest checks `host_sleeping` before its `write_idx` store is globally visible, a block I/O or ADB packet stalls permanently; pin the Dekker fence protocol with a high-contention doorbell/sleep stress test.
- **Unaligned, out-of-bounds, cross-slab, or RO-violating `qiv_blk` DMA descriptors from guest:** A malformed or cross-slab `QivBlkRequest` (`length == 0`, unaligned sector/length, `sector + sectors > capacity`, `guest_gpa` inside MMIO hole or crossing a 64 MiB slab boundary, or `WRITE` to an RO disk) must never crash the host or corrupt memory — reject cleanly with `-EINVAL` / `-EROFS` / `-EIO` completion status.
- **ADB TCP disconnect / reconnect mid-stream without hanging `/dev/qiv_adb` or corrupting framing:** Abruptly closing a TCP client mid-transfer must drop `host_connected = 0`, increment `host_session_id`, wake blocked guest `read()`/`poll()` with EOF, reset rings cleanly on reconnect, and reject malformed ADB headers (`magic != cmd ^ 0xFFFFFFFF` or `data_length > 1 MiB`).
- **Host ADB listener accidentally binding wildcard `0.0.0.0` or dual-stack IPv6 `::`:** Must construct `AF_INET` socket bound strictly to `htonl(INADDR_LOOPBACK)` and verify via `getsockname()` + live OS TCP table check (`GetTcpTable2` / `netstat`).
- **Clean VM shutdown while `qiv_blk` IOCP and `qiv_adb` Winsock2 worker threads are blocked:** Calling `Vm::request_stop()` + `Vm::join()` + `~Vm()` must cancel/wake all device threads, drain in-flight overlapped I/O before releasing `SlabAllocator` and `WhpxPartition`, and finish within `< 500 ms` with zero leaked Win32 handles or sockets.

---

## File Structure

| File | Responsibility |
|---|---|
| `common/include/qiv/abi/qiv_blk_abi.h` | C11/C++23 ABI for `QivBlkConfig`, `QivBlkRequest`, `QivBlkCompletion`, opcodes, and status codes |
| `common/include/qiv/abi/qiv_adb_abi.h` | C11/C++23 ABI for `QivAdbControlPage` (`host_session_id`, `host_connected`, `guest_ready`), ADB `amessage` constants (`1 MiB` max payload) |
| `host/vmm/ioapic.hpp`, `host/vmm/ioapic.cpp` | Upgrade `VirtualIoApic` to lazily manage persistent `WHvCreateTrigger` (`WHvTriggerTypeInterrupt`) per unmasked edge-triggered physical GSI (`SetEvent` fast-path) |
| `host/vmm/qiv_bus.hpp`, `host/vmm/qiv_bus.cpp` | Fixed-GPA `0xFE00_0000` discovery page, `0xFE01_0000..0xFE3F_FFFF` shmem ring allocator, `WHvCreateNotificationPort` doorbells (`0xFE00_1000`), and `IoBus` MMIO wiring |
| `host/devices/CMakeLists.txt` | Static library `qiv_devices` linking `qiv_vmm`, `qiv_abi`, `Ws2_32.lib` |
| `host/devices/qiv_blk.hpp`, `host/devices/qiv_blk.cpp` | Host paravirt block backend using `CreateFileW(FILE_FLAG_OVERLAPPED)`, IOCP async `ReadFile`/`WriteFile`, `FlushFileBuffers`, and per-I/O `SlabLease` pinning |
| `host/devices/qiv_adb.hpp`, `host/devices/qiv_adb.cpp` | Host Winsock2 TCP listener (`127.0.0.1:5555` strictly) splicing raw ADB frames (24B header + ≤1 MiB payload) across 2 MiB bidirectional SPSC ring |
| `host/vmm/io_bus.hpp`, `host/vmm/io_bus.cpp`, `host/vmm/vm.hpp`, `host/vmm/vm.cpp` | Integrate `QivBus`, optional `QivBlkDevice` list, and optional `QivAdbBridge` into `Vm` lifecycle and clean teardown ordering |
| `host/app/headless_runner.hpp`, `host/app/headless_runner.cpp`, `host/app/main.cpp` | Add `--blk <path>[:ro]` (repeatable) and `--adb-port <port>` (default `5555`, `0` disables) CLI options |
| `guest/kernel/drivers/qiv/Kconfig`, `Makefile`, `qiv_bus.h`, `qiv_bus.c` | Built-in Linux 6.1 `qiv_bus` driver discovering `0xFE00_0000` devices, mapping doorbells, and providing SPSC ring helpers |
| `guest/kernel/drivers/qiv/qiv_blk.c` | Built-in Linux 6.1 `blk-mq` driver exposing `/dev/qiv_blk0..N` (RO/RW, flush, multi-segment DMA) |
| `guest/kernel/drivers/qiv/qiv_adb.c` | Built-in Linux 6.1 `miscdevice` driver exposing `/dev/qiv_adb` (blocking `read`/`write`/`poll`, session EOF) |
| `guest/kernel/scripts/build_kernel.sh`, `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment` | Sync `guest/kernel/drivers/qiv/` + `common/include/qiv/abi/` into WSL2 Linux tree and enable `CONFIG_QIV_BUS=y`, `CONFIG_QIV_BLK=y`, `CONFIG_QIV_ADB=y` |
| `guest/tests/qiv_adbd/qiv_adbd.c`, `guest/tests/initramfs/build_initramfs.sh`, `guest/tests/initramfs/init` | Minimal static guest ADB daemon (`A_CNXN` v`0x01000001`, `MAXDATA=1 MiB`, `shell:`/`shell,v2:`, `sync:` `SEND`/`RECV`/`STAT`, `logcat`) bundled into `initramfs.cpio.gz` |
| `guest/android/adbd/transport_qiv_shmem.cpp` | Phase 4 AOSP `adbd` transport adapter implementing `/dev/qiv_adb` packet I/O (`ro.adb.secure=1`) |
| `host/tests/test_qiv_bus.cpp`, `test_qiv_blk.cpp`, `test_qiv_adb.cpp`, `test_phase2_io_and_adb.cpp` | Unit & end-to-end Catch2 tests covering all Phase 2 invariants and the full verification gate |

---

### Task 1: Shared C11/C++23 Block & ADB ABI Headers (`qiv_blk_abi.h`, `qiv_adb_abi.h`)

**Files:**
- Create: `common/include/qiv/abi/qiv_blk_abi.h`
- Create: `common/include/qiv/abi/qiv_adb_abi.h`
- Modify: `host/tests/test_abi_c11.c`
- Modify: `host/tests/test_spsc_ring.cpp`

**Interfaces:**
- Produces (C11 & C++23):
  - `qiv_blk_abi.h`:
    - `QIV_BLK_SECTOR_SIZE = 512u`, `QIV_BLK_FLAG_READONLY = (1u << 0)`, `QIV_BLK_FLAG_FLUSH = (1u << 1)`
    - `enum QivBlkOp { QIV_BLK_OP_READ = 0, QIV_BLK_OP_WRITE = 1, QIV_BLK_OP_FLUSH = 2 }`
    - `enum QivBlkStatus { QIV_BLK_STATUS_OK = 0, QIV_BLK_STATUS_IOERR = 1, QIV_BLK_STATUS_RO = 2, QIV_BLK_STATUS_INVAL = 3 }`
    - `struct QivBlkConfig` (64 bytes, placed at `aux_gpa`): `capacity_sectors`, `sector_size`, `flags`, `max_segment_bytes`, `req_ring_offset`, `req_ring_size`, `rsp_ring_offset`, `rsp_ring_size`, reserved padding.
    - `struct QivBlkRequest` (64 bytes): `req_id`, `op`, `flags`, `sector`, `guest_gpa`, `length`, `reserved[5]`.
    - `struct QivBlkCompletion` (32 bytes): `req_id`, `status`, `bytes_transferred`, `reserved[4]`.
  - `qiv_adb_abi.h`:
    - `QIV_ADB_MAGIC = 0x51495641u` (`"QIVA"`), `QIV_ADB_PROTOCOL_VERSION = 0x01000001u`, `QIV_ADB_MAX_PAYLOAD = (1024u * 1024u)` (1 MiB), `QIV_ADB_HEADER_BYTES = 24u`, `QIV_ADB_DEFAULT_PORT = 5555u`, `QIV_ADB_RING_CAPACITY = (1024u * 1024u)` (1 MiB per direction = 2 MiB bidirectional).
    - `struct QivAdbControlPage` (64 bytes at `aux_gpa`): `magic`, `version`, `host_connected`, `host_session_id`, `guest_ready`, `guest_session_ack`, `tx_ring_offset` (guest→host), `tx_ring_size`, `rx_ring_offset` (host→guest), `rx_ring_size`, reserved padding.
    - `struct QivAdbMessageHeader` (24 bytes): `command`, `arg0`, `arg1`, `data_length`, `data_check`, `magic`.

- [ ] **Step 1: Write failing C11 and C++23 ABI layout assertions**

Extend `host/tests/test_abi_c11.c` and `host/tests/test_spsc_ring.cpp` to include `qiv_blk_abi.h` and `qiv_adb_abi.h` and verify exact `sizeof`/`offsetof` invariants (`QivBlkConfig == 64`, `QivBlkRequest == 64`, `QivBlkCompletion == 32`, `QivAdbControlPage == 64`, `QivAdbMessageHeader == 24`, `QIV_ADB_MAX_PAYLOAD == 1048576`).

- [ ] **Step 2: Run build to confirm RED**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `qiv_blk_abi.h` / `qiv_adb_abi.h`.

- [ ] **Step 3: Create `qiv_blk_abi.h` and `qiv_adb_abi.h`**

Include both `_Static_assert` (C11) and `static_assert` (C++23) with dual SPDX header `PolyForm-Noncommercial-1.0.0 OR GPL-2.0-only`.

- [ ] **Step 4: Build & test GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add common/include/qiv/abi/qiv_blk_abi.h common/include/qiv/abi/qiv_adb_abi.h host/tests/test_abi_c11.c host/tests/test_spsc_ring.cpp
git commit -m "feat(abi): add C11/C++23 qiv_blk and qiv_adb shared-memory protocol headers"
```

---

### Task 2: Host `QivBus` Discovery MMIO, Doorbells, Shmem Ring Allocator & `WHvCreateTrigger` IOAPIC

**Files:**
- Modify: `host/vmm/ioapic.hpp`, `host/vmm/ioapic.cpp`
- Create: `host/vmm/qiv_bus.hpp`, `host/vmm/qiv_bus.cpp`
- Modify: `host/vmm/io_bus.hpp`, `host/vmm/io_bus.cpp`
- Modify: `host/vmm/CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Create: `host/tests/test_qiv_bus.cpp`

**Interfaces:**
- Consumes: `WhpxPartition`, `VirtualIoApic`, `IoBus`, `qiv_bus_abi.h`, `qiv_ring.h`.
- Produces (`namespace qiv::vmm`):
  - `VirtualIoApic`: maintains cached persistent `(WHV_TRIGGER_HANDLE, HANDLE)` per GSI when constructed with `const WhpxPartition&`, lazily re-creating the trigger when Linux programs/updates an unmasked edge-triggered physical redirection entry, and signaling via `SetEvent(event)` in `raise_gsi()` (falling back to `WHvRequestInterrupt` for logical/level entries). Cleans up all triggers and Win32 event handles in `~VirtualIoApic()`.
  - `struct QivBusAllocation`: `uint32_t slot; uint32_t gsi; uint32_t doorbell_offset; HANDLE doorbell_event; uint64_t ring_gpa; uint8_t* ring_host_ptr; uint64_t ring_size; uint64_t aux_gpa; uint8_t* aux_host_ptr; uint64_t aux_size;`.
  - `class QivBus`:
    - `static std::expected<QivBus, std::string> create(const WhpxPartition& partition, VirtualIoApic* ioapic);`
    - `std::expected<QivBusAllocation, std::string> register_device(QivDeviceId device_id, uint64_t ring_size, uint64_t aux_size, uint64_t features = 0);`
      - Allocates page-aligned RW host shmem (`VirtualAlloc`) and maps it into `[QIV_GPA_RINGS_BASE, QIV_GPA_RINGS_BASE + 0x3F0000)` via `WHvMapGpaRange(Read | Write)`.
      - Assigns unique slot (`0..15`), unused legacy IOAPIC GSI starting at `10` (`10..15`, then `5..7`), `doorbell_offset = slot * QIV_DOORBELL_STRIDE`, creates Win32 auto-reset event + `WHvCreateNotificationPort(WHvNotificationPortTypeDoorbell, QIV_GPA_DOORBELL_BASE + doorbell_offset, 4, event)`.
      - Populates `QivBusHeader` (`magic = QIV_BUS_MAGIC`, `version = QIV_BUS_VERSION`, `num_devices`) and `QivBusDeviceDesc` (`QIV_DEV_FLAG_PRESENT`).
    - `void raise_device_irq(uint32_t slot) noexcept;`
    - `uint32_t read_mmio(uint64_t offset) noexcept;` / `void write_mmio(uint64_t offset, uint32_t value) noexcept;` (wired into `IoBus::dispatch_mmio` for `QIV_GPA_BUS_MMIO..QIV_GPA_BUS_MMIO + 0xFFF`).

- [ ] **Step 1: Write failing `test_qiv_bus.cpp` tests (including Review Focus #1 doorbell wakeup test)**

Test:
1. `QivBus::create` + registering 3 devices (`QIV_DEV_BLK`, `QIV_DEV_BLK`, `QIV_DEV_ADB`) populates `QivBusHeader` (`magic == "QIVB"`, `num_devices == 3`) and non-overlapping `ring_gpa`/`aux_gpa` inside `[0xFE01_0000, 0xFE40_0000)`, unique GSIs (`10, 11, 12`) avoiding COM1 (`4`) and SCI (`9`), and valid Win32 doorbell events.
2. Reading `QIV_GPA_BUS_MMIO` through `IoBus::dispatch_mmio` returns exact header & descriptor bytes; exceeding `QIV_GPA_RINGS_BASE` aperture or 16 slots fails cleanly without leaking handles.
3. Live 64-bit guest micro-test: guest writes `1` to `QIV_GPA_DOORBELL_BASE` (slot 0 doorbell) -> host's `WaitForSingleObject(doorbell_event, 1000)` wakes with `WAIT_OBJECT_0` and **`mmio_exits == 0`** (proving zero-exit WHPX kernel doorbell delivery!).
4. `VirtualIoApic` with real `WhpxPartition` creates a persistent `WHvCreateTrigger` when GSI 10 is programmed & unmasked, survives vector updates, and cleans up cleanly on destruction.

- [ ] **Step 2: Run build to confirm RED**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `qiv_bus.hpp`.

- [ ] **Step 3: Implement `VirtualIoApic` trigger caching, `QivBus`, and `IoBus` MMIO routing**

Ensure `~QivBus()` deletes all `WHV_NOTIFICATION_PORT_HANDLE`s, closes all doorbell `HANDLE`s, unmaps all ring GPAs via `WHvUnmapGpaRange`, and `VirtualFree(..., MEM_RELEASE)`s host buffers cleanly.

- [ ] **Step 4: Build & test GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS (including live zero-exit WHPX doorbell test!).

- [ ] **Step 5: Commit**

```powershell
git add host/vmm/ioapic.hpp host/vmm/ioapic.cpp host/vmm/qiv_bus.hpp host/vmm/qiv_bus.cpp host/vmm/io_bus.hpp host/vmm/io_bus.cpp host/vmm/CMakeLists.txt host/tests/CMakeLists.txt host/tests/test_qiv_bus.cpp
git commit -m "feat(vmm): implement qiv_bus MMIO discovery, WHPX doorbells, shmem rings, and WHvCreateTrigger IOAPIC"
```

---

### Task 3: Host Paravirtualized Block Device (`QivBlkDevice`) with Overlapped Async I/O & `SlabLease` Pinning

**Files:**
- Create: `host/devices/CMakeLists.txt`
- Create: `host/devices/qiv_blk.hpp`, `host/devices/qiv_blk.cpp`
- Modify: `CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Create: `host/tests/test_qiv_blk.cpp`

**Interfaces:**
- Consumes: `QivBus`, `SlabAllocator` (`acquire_gpa_range` / `SlabLease`), `SpscRingView`, `qiv_blk_abi.h`.
- Produces (`namespace qiv::devices`):
  - `struct QivBlkConfigOptions { std::filesystem::path image_path; bool read_only = false; };`
  - `class QivBlkDevice`:
    - `static std::expected<std::unique_ptr<QivBlkDevice>, std::string> create(QivBus& bus, SlabAllocator& slabs, const QivBlkConfigOptions& opts);`
    - `void start();`
    - `void stop();` (wakes worker, cancels/drains in-flight overlapped I/O, joins thread cleanly within `< 500 ms`)
    - `uint64_t capacity_sectors() const noexcept;` / `bool read_only() const noexcept;` / `uint32_t slot() const noexcept;`

- [ ] **Step 1: Write failing `test_qiv_blk.cpp` tests (including Review Focus #1, #2, #5)**

Test:
1. Creates a temp 1 MiB file on disk, attaches `QivBlkDevice` (RW), submits `QIV_BLK_OP_WRITE`, `QIV_BLK_OP_FLUSH`, and `QIV_BLK_OP_READ` requests via the SPSC request ring + doorbell event into committed guest `SlabAllocator` RAM, verifies exact byte round-trip + completion statuses + IRQ trigger callbacks.
2. Review Focus #2 (malformed / boundary requests): rejects `WRITE` on a `read_only = true` disk (`QIV_BLK_STATUS_RO`), rejects out-of-range sector/overflow (`sector + sectors > capacity_sectors`), rejects `length == 0` or non-512-aligned length (`QIV_BLK_STATUS_INVAL`), rejects unmapped/MMIO-hole `guest_gpa` (`QIV_BLK_STATUS_IOERR`), and handles a multi-sector read/write **spanning a 64 MiB slab boundary** cleanly!
3. Review Focus #1 & #5: bursts 2,000 back-to-back async reads/writes while alternating sleep/wake (`host_sleeping`), verifies 0 dropped completions, verifies idle worker sleeps at `host_sleeping == 1`, and confirms `stop()` joins in `< 200 ms`.

- [ ] **Step 2: Run build to confirm RED**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `qiv_blk.hpp`.

- [ ] **Step 3: Implement `QivBlkDevice` (`host/devices/qiv_blk.*`)**

Architecture:
- Opens backing image with `CreateFileW(..., FILE_FLAG_OVERLAPPED, ...)` (`GENERIC_READ` only for `read_only`, `GENERIC_READ | GENERIC_WRITE` for RW); validates file size is non-zero and `>= 512` bytes.
- Initializes two 16 KiB SPSC rings inside `ring_host_ptr` (request ring `guest->host` at offset `0`, completion ring `host->guest` at offset `0x5000` — total `ring_size = 0xA000` = 40 KiB, page-aligned) and writes `QivBlkConfig` into `aux_host_ptr`.
- Uses a Win32 IOCP (`CreateIoCompletionPort`) + dedicated dispatcher/completion architecture:
  - Worker waits on `WaitForMultipleObjects({stop_event, doorbell_event, iocp_notify_event})` (or a paired doorbell-feeder + IOCP completion loop) with `req_ring.set_host_sleeping(true)` + `readable_bytes()` re-check before blocking — **0% CPU when idle**.
  - For each valid `READ`/`WRITE`, acquires `SlabLease`(s) covering `[guest_gpa, guest_gpa + length)` (supporting cross-slab spans by issuing sequential or multi-segment overlapped `ReadFile`/`WriteFile` with the `SlabLease` owned by the in-flight `IoOp` struct!), completes via `GetQueuedCompletionStatus`, releases the `SlabLease`s, pushes `QivBlkCompletion`, and calls `bus_->raise_device_irq(slot_)`.
  - For `FLUSH`, drains pending writes and calls `FlushFileBuffers(file_handle_)`.

- [ ] **Step 4: Build & test GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add CMakeLists.txt host/devices/CMakeLists.txt host/devices/qiv_blk.hpp host/devices/qiv_blk.cpp host/tests/CMakeLists.txt host/tests/test_qiv_blk.cpp
git commit -m "feat(devices): implement overlapped async QivBlkDevice with SlabLease DMA pinning"
```

---

### Task 4: Host Shared-Memory ADB Bridge (`QivAdbBridge`, Strictly `127.0.0.1:5555`)

**Files:**
- Create: `host/devices/qiv_adb.hpp`, `host/devices/qiv_adb.cpp`
- Modify: `host/devices/CMakeLists.txt`
- Modify: `host/tests/CMakeLists.txt`
- Create: `host/tests/test_qiv_adb.cpp`

**Interfaces:**
- Consumes: `QivBus`, `SpscRingView`, `qiv_adb_abi.h`, Winsock2 (`Ws2_32.lib`).
- Produces (`namespace qiv::devices`):
  - `struct QivAdbConfig { uint16_t port = QIV_ADB_DEFAULT_PORT; };` (`port = 0` lets OS pick an ephemeral loopback port for unit tests!)
  - `class QivAdbBridge`:
    - `static std::expected<std::unique_ptr<QivAdbBridge>, std::string> create(QivBus& bus, const QivAdbConfig& cfg = {});`
    - `void start();`
    - `void stop();`
    - `uint16_t bound_port() const noexcept;`
    - `uint32_t bound_ipv4_host_order() const noexcept;` (MUST always equal `INADDR_LOOPBACK` = `0x7F000001u`)

- [ ] **Step 1: Write failing `test_qiv_adb.cpp` tests (including Review Focus #3, #4, #5)**

Test:
1. Review Focus #4: `QivAdbBridge::create(bus, {.port = 0})` binds strictly to `127.0.0.1` (`bound_ipv4_host_order() == INADDR_LOOPBACK`), verified via `getsockname()` and connecting a loopback Winsock2 client to `127.0.0.1:bound_port()`.
2. Full bidirectional raw ADB frame round-trip: client sends a **1 MiB** `A_WRTE` frame (24-byte valid `QivAdbMessageHeader` + 1,048,576-byte payload) over TCP -> simulated guest reads exact bytes from `rx_ring` (`host->guest`), writes a **1 MiB** reply frame into `tx_ring` (`guest->host`) + signals doorbell -> TCP client receives exact 1,048,600 bytes intact!
3. Review Focus #3: abrupt TCP client disconnect drops `ctrl->host_connected` to `0` and fires guest IRQ; reconnecting a second TCP client increments `ctrl->host_session_id`, sets `host_connected = 1`, and completes a clean second frame exchange; malformed header (`magic != cmd ^ 0xFFFFFFFF` or `data_length > 1 MiB`) cleanly closes the offending TCP connection without crashing the bridge.
4. Review Focus #5: `stop()` while idle or mid-session joins all threads within `< 250 ms`.

- [ ] **Step 2: Run build to confirm RED**

Run: `.\tools\build.ps1 -Preset clang-cl-debug`
Expected: FAIL with missing `qiv_adb.hpp`.

- [ ] **Step 3: Implement `QivAdbBridge` (`host/devices/qiv_adb.*`)**

Architecture:
- Allocates `ring_size = 2 * 0x101000` (`2,105,344` bytes = two 4 KiB-aligned 1 MiB SPSC rings: `tx_ring` guest→host at `0x0`, `rx_ring` host→guest at `0x101000`) and `aux_size = 4096` (`QivAdbControlPage`).
- Uses `WSAStartup`/`WSACleanup` RAII refcount, `AF_INET` TCP socket with `SO_EXCLUSIVEADDRUSE` / `TCP_NODELAY`, bound strictly to `sin_addr.s_addr = htonl(INADDR_LOOPBACK)`.
- Event-driven `WSAEventSelect` + `WSAWaitForMultipleEvents` (`stop_event`, `listen_event`, `client_event`, `doorbell_event`):
  - Validates every inbound TCP ADB frame header (`magic == (command ^ 0xFFFFFFFFu)` and `data_length <= QIV_ADB_MAX_PAYLOAD`) before streaming bytes into `rx_ring` (`host->guest`) and pulsing guest IRQ.
  - Streams outbound bytes from `tx_ring` (`guest->host`) to the active TCP socket whenever `doorbell_event` or `FD_WRITE` fires; sets `tx_ring.set_host_sleeping(true)` + re-checks `readable_bytes()` before sleeping so idle CPU stays **0.0%**.
  - On TCP close/error: closes client socket, resets `ctrl->host_connected = 0`, fires guest IRQ so `/dev/qiv_adb` wakes with EOF.

- [ ] **Step 4: Build & test GREEN**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 5: Commit**

```powershell
git add host/devices/CMakeLists.txt host/devices/qiv_adb.hpp host/devices/qiv_adb.cpp host/tests/CMakeLists.txt host/tests/test_qiv_adb.cpp
git commit -m "feat(devices): implement loopback-only 127.0.0.1 QivAdbBridge over 2 MiB SPSC ring"
```

---

### Task 5: Integrate `QivBus`, `QivBlkDevice`, & `QivAdbBridge` into `Vm` & Headless CLI

**Files:**
- Modify: `host/vmm/vm.hpp`, `host/vmm/vm.cpp`, `host/vmm/CMakeLists.txt` (or link `qiv_devices` cleanly without circular dep: `Vm` owns `QivBus` + opaque/base `IParavirtDevice` lifecycle hooks or `host/app` / `Vm` links `qiv_devices` — **Decision:** `qiv_vmm` owns `QivBus` and `Vm` exposes `QivBus& bus()`, `SlabAllocator& slabs()`, and `register_device_lifecycle(start_cb, stop_cb)` OR `VmConfig` configures `blk_disks` / `adb_port` in a clean `host/devices/vm_devices.*` or `host/devices` depending on `qiv_vmm` so `qiv_vmm` stays cleanly independent of Winsock2!).
  - **Clean layering rule:** Keep `qiv_vmm` free of `Ws2_32.lib`! `Vm` owns `QivBus` (`qiv_bus_`) and exposes `qiv_bus()` + `slabs()`, while `host/devices/device_set.hpp/.cpp` (`class DeviceSet`) attaches `QivBlkDevice`s and `QivAdbBridge` to a `Vm`, starts them before `vm->start()`, and stops/destroys them before `vm` teardown!
- Create: `host/devices/device_set.hpp`, `host/devices/device_set.cpp`
- Modify: `host/app/CMakeLists.txt`, `host/app/headless_runner.hpp`, `host/app/headless_runner.cpp`, `host/app/main.cpp`

**Interfaces:**
- Produces:
  - `Vm::qiv_bus()`, `Vm::slabs()` accessors (plus `Vm::create_and_load` creates `QivBus` before `IoBus` so `QIV_GPA_BUS_MMIO` is wired into `IoBus`).
  - `struct DeviceSetConfig { std::vector<QivBlkConfigOptions> blk_disks; bool enable_adb = false; uint16_t adb_port = QIV_ADB_DEFAULT_PORT; };`
  - `class DeviceSet`: `create(vmm::Vm& vm, const DeviceSetConfig& cfg)`, `start()`, `stop()`, `adb_bound_port()`.
  - CLI flags on `qivplayer.exe --headless`:
    - `--blk <path>[:ro]` (repeatable)
    - `--adb-port <port>` (default `5555`; `0` disables ADB bridge)

- [ ] **Step 1: Update `Vm` to own `QivBus` and wire `QIV_GPA_BUS_MMIO` into `IoBus`, add `DeviceSet` and CLI flags**

Add a quick unit test in `test_qiv_bus.cpp` verifying `DeviceSet` attaches a temp block image + loopback ADB bridge to a `Vm`, starts cleanly, and stops cleanly in `< 250 ms` without leaking handles.

- [ ] **Step 2: Build & test Debug + RelWithDebInfo**

Run: `.\tools\build.ps1 -Preset clang-cl-debug; .\tools\test.ps1 -Preset clang-cl-debug`
Expected: PASS.

- [ ] **Step 3: Commit**

```powershell
git add host/vmm/vm.hpp host/vmm/vm.cpp host/devices/CMakeLists.txt host/devices/device_set.hpp host/devices/device_set.cpp host/app/CMakeLists.txt host/app/headless_runner.hpp host/app/headless_runner.cpp host/app/main.cpp host/tests/test_qiv_bus.cpp
git commit -m "feat(app,devices): wire QivBus, DeviceSet, --blk, and --adb-port into headless Vm runner"
```

---

### Task 6: Built-In Guest Linux 6.1 Drivers (`qiv_bus.c`, `qiv_blk.c`, `qiv_adb.c`) & Kernel Rebuild

**Files:**
- Create: `guest/kernel/drivers/qiv/Kconfig`
- Create: `guest/kernel/drivers/qiv/Makefile`
- Create: `guest/kernel/drivers/qiv/qiv_bus.h`
- Create: `guest/kernel/drivers/qiv/qiv_bus.c`
- Create: `guest/kernel/drivers/qiv/qiv_blk.c`
- Create: `guest/kernel/drivers/qiv/qiv_adb.c`
- Modify: `guest/kernel/configs/linux-6.1-qiv-x86_64.fragment`
- Modify: `guest/kernel/scripts/build_kernel.sh`

**Interfaces:**
- Kernel drivers (all `SPDX-License-Identifier: GPL-2.0-only`, consuming `common/include/qiv/abi/qiv_ring.h`, `qiv_bus_abi.h`, `qiv_blk_abi.h`, `qiv_adb_abi.h`):
  - `qiv_bus.c`:
    - Maps `QIV_GPA_BUS_MMIO` (`ioremap`) and `QIV_GPA_DOORBELL_BASE` (`ioremap`), verifies `magic == QIV_BUS_MAGIC && version == QIV_BUS_VERSION`, registers `qiv_bus_type`, probes each `QivBusDeviceDesc` slot, and exports `qiv_bus_ring_doorbell()`, `qiv_driver_register()`, and C SPSC ring helpers (`qiv_ring_push`, `qiv_ring_pop`, `qiv_ring_readable`, `qiv_ring_writable`).
  - `qiv_blk.c`:
    - Binds to `QIV_DEV_BLK`, reads `QivBlkConfig` (`memremap`), creates `blk-mq` disk `/dev/qiv_blk0`, `/dev/qiv_blk1`, ..., sets read-only when `QIV_BLK_FLAG_READONLY`, queues multi-segment DMA `QivBlkRequest`s (splitting `bio_vec` pages), wakes host via doorbell only when `host_sleeping != 0`, and finishes requests in `request_irq(qdev->gsi, ...)` handler!
  - `qiv_adb.c`:
    - Binds to `QIV_DEV_ADB`, registers `/dev/qiv_adb` (`miscdevice`), maps 2 MiB bidirectional SPSC rings + `QivAdbControlPage`, supports blocking `read()` / `write()` / `poll()` via `wait_queue_head_t` woken by `request_irq(qdev->gsi, ...)`, returns `0` (EOF) on `host_connected == 0` / session change, and rings doorbell only when `host_sleeping != 0`.
  - `build_kernel.sh`:
    - Syncs `guest/kernel/drivers/qiv/*` and `common/include/qiv/abi/*.h` into `${SRC_DIR}/drivers/qiv/`, wires `source "drivers/qiv/Kconfig"` and `obj-$(CONFIG_QIV_BUS) += qiv/` idempotently into `drivers/Kconfig` and `drivers/Makefile`, enables `CONFIG_QIV_BUS=y`, `CONFIG_QIV_BLK=y`, `CONFIG_QIV_ADB=y`, and verifies them in `REQUIRED_Y`.

- [ ] **Step 1: Implement `qiv_bus`, `qiv_blk`, `qiv_adb` kernel drivers and update `build_kernel.sh` + kernel config fragment**

- [ ] **Step 2: Rebuild Linux `6.1.193` LTS in WSL2 and verify clean zero-warning compile**

Run: `.\tools\wsl-kernel.ps1 -KernelOnly`
Expected: `ALL REQUIRED KERNEL CONFIGS VERIFIED` (including `CONFIG_QIV_BUS=y`, `CONFIG_QIV_BLK=y`, `CONFIG_QIV_ADB=y`), `bzImage` staged cleanly into `build/guest/bzImage`.

- [ ] **Step 3: Boot smoke test confirming `/dev/qiv_blk0`, `/dev/qiv_blk1`, and `/dev/qiv_adb` appear in `devtmpfs`**

Run `qivplayer.exe --headless` with temp disk + `--adb-port 5555` and verify kernel dmesg logs `qiv_bus`, `qiv_blk0`, `qiv_adb` with zero errors/panics and Phase 1 boot gate stays `< 1.0 s` / `0.000%` idle CPU.

- [ ] **Step 4: Commit**

```powershell
git add guest/kernel/drivers/qiv/ guest/kernel/configs/linux-6.1-qiv-x86_64.fragment guest/kernel/scripts/build_kernel.sh
git commit -m "feat(guest): add built-in Linux 6.1 qiv_bus, qiv_blk, and qiv_adb paravirtualized drivers"
```

---

### Task 7: Guest `qiv_adbd` Daemon, AOSP `transport_qiv_shmem.cpp`, & Phase 2 Full Verification Gate

**Files:**
- Create: `guest/tests/qiv_adbd/qiv_adbd.c`
- Create: `guest/android/adbd/transport_qiv_shmem.cpp`
- Modify: `guest/tests/initramfs/build_initramfs.sh`
- Modify: `guest/tests/initramfs/init`
- Modify: `host/tests/CMakeLists.txt`
- Create: `host/tests/test_phase2_io_and_adb.cpp`

**Interfaces:**
- Produces:
  - Static x86_64 `/bin/qiv_adbd` compiled in WSL2 and bundled into `build/guest/initramfs.cpio.gz` (plus `/bin/logcat` shim dumping `dmesg`/`/dev/kmsg`), started automatically by `/init` in the background if `/dev/qiv_adb` exists (while keeping Phase 1 headless boot untouched when `--adb-port 0` / no `qiv_adb` device!).
  - `guest/android/adbd/transport_qiv_shmem.cpp`: AOSP 16 `adbd` transport module implementing `init_qiv_shmem_transport()` over `/dev/qiv_adb` (24-byte `amessage` + 1 MiB `MAX_PAYLOAD`, `ro.adb.secure=1`).
  - Automated **Phase 2 Verification Gate (`test_phase2_io_and_adb.cpp`)**:
    1. Builds a real EROFS RO image (`mkfs.erofs` via WSL2 or staged fixture) and a real 160 MiB sparse ext4 RW image (`mke2fs -t ext4` via WSL2).
    2. Boots `bzImage` + `initramfs.cpio.gz` with `qiv_blk0` (EROFS RO), `qiv_blk1` (ext4 RW), and `qiv_adb` bound strictly to `127.0.0.1:5555` (verifying `GetTcpTable2` shows ONLY `127.0.0.1:5555`, NEVER `0.0.0.0:5555`).
    3. Mounts `/dev/qiv_blk0` (EROFS RO -> `/mnt/sys`) and `/dev/qiv_blk1` (ext4 RW -> `/mnt/data`) inside guest, verifies SHA-256 of EROFS fixture and verifies write refusal on RO mount.
    4. Runs real Windows `adb.exe`:
       - `adb connect 127.0.0.1:5555`
       - `adb -s 127.0.0.1:5555 shell "uname -r; nproc; ls /sys/class/net"` (asserting `6.1.*`, `2`, and ONLY `lo` — zero virtual NIC!)
       - `adb -s 127.0.0.1:5555 logcat -d` (asserting kernel/guest logs returned cleanly!)
       - Generates a 100 MiB pseudo-random file on host, computes host SHA-256, runs **`adb -s 127.0.0.1:5555 push <file> /mnt/data/test100m.bin`**, runs `adb -s 127.0.0.1:5555 shell "sha256sum /mnt/data/test100m.bin"`, and asserts exact SHA-256 match!
    5. Disconnects `adb`, waits 5.0 seconds at idle, asserts **< 1.0%** idle host CPU, **`halt_exits == 0`**, **`unhandled_exits == 0`**, and clean shutdown in **`< 500 ms`**.

- [ ] **Step 1: Implement `qiv_adbd.c`, `transport_qiv_shmem.cpp`, update `build_initramfs.sh` + `init`, and rebuild `initramfs.cpio.gz`**

Run: `.\tools\wsl-kernel.ps1 -InitramfsOnly`
Expected: Static `/bin/qiv_adbd` compiled cleanly with zero warnings and staged into `build/guest/initramfs.cpio.gz`.

- [ ] **Step 2: Write `host/tests/test_phase2_io_and_adb.cpp` and run full Debug + RelWithDebInfo suites**

Run:
```powershell
.\tools\build.ps1 -Preset clang-cl-debug
.\tools\test.ps1 -Preset clang-cl-debug
.\tools\build.ps1 -Preset clang-cl-relwithdebinfo
.\tools\test.ps1 -Preset clang-cl-relwithdebinfo
```
Expected: ALL Phase 0 + Phase 1 + Phase 2 tests PASS, including 100 MiB `adb push` SHA-256 match, EROFS + ext4 mounts, `127.0.0.1:5555` exclusive bind check, zero virtual NIC, and `< 1.0%` idle host CPU!

- [ ] **Step 3: Commit**

```powershell
git add guest/tests/qiv_adbd/qiv_adbd.c guest/android/adbd/transport_qiv_shmem.cpp guest/tests/initramfs/build_initramfs.sh guest/tests/initramfs/init host/tests/CMakeLists.txt host/tests/test_phase2_io_and_adb.cpp
git commit -m "feat(guest,tests): add qiv_adbd, AOSP shmem ADB transport, and Phase 2 EROFS/ext4/100MB ADB push gate"
```

---

### Final Gate: Fresh-Context Whole-Branch Code Review (`f3262c1..HEAD`)

- Dispatch a read-only Pro reviewer subagent covering all Phase 2 commits against this plan, the architecture spec, all 5 Review Focus items, and `phase2-ledger.md`.
- Execute one TDD fix pass (RED → GREEN + full Debug & RelWithDebInfo suite) for all Critical/Important findings before closing Phase 2.
