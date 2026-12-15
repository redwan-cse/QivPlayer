<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Vulkan Wire Validation Oracle Corpus (`guest/tests/fuzz_corpus/vk_wire/`)

This directory holds the seed corpus, regression inputs, and VUID waiver list for QivPlayer's
Mesa Lavapipe + `VK_LAYER_KHRONOS_validation` fuzz oracle (`guest/tests/fuzz_vulkan_wire_oracle.cpp`).

## File Format

Each binary file under `seeds/` and `regressions/` is a sequence of length-prefixed Vulkan wire v4
packets written by `qiv::gfx::VulkanWireRecorder`:

```text
repeated:
  uint32_t packet_len_le
  uint8_t  packet_bytes[packet_len_le]   // QivVkPacketHeader + payload
```

Any `QIV_VK_OP_QIV_BIND_ANDROID_COLOR_BUFFER` packet has its 16-byte ColorBuffer capability token
zeroed before hitting disk.

## Provenance and Size Limits

- **Test APKs and first-party test harnesses only:** seeds come strictly from QivPlayer's own
  Lavapipe unit harness and first-party test APKs (`QivVkTestApk`, `QivVk3DTestApk`). Third-party
  app recordings must never be committed here.
- **Size caps (enforced by `tools/check_hygiene.py`):**
  - Each corpus file: `<= 256 KiB`
  - Total `seeds/` directory: `<= 8 MiB`
- Minimized with `libFuzzer -merge=1`.

## Waivers (`WAIVED_VUIDS.txt`)

- `WAIVED_VUIDS.txt` starts empty.
- Any validation error triggered by the oracle is fixed in `host/gfx/vulkan_wire_decoder.cpp` or
  `host/gfx/vulkan_cmd_replay.cpp` and its triggering input is saved under `regressions/`.
- A VUID may be waived only with an explicit safety rationale and owner review approval.
