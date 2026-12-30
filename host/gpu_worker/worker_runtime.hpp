// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "gpu_worker/gpu_worker_ipc.hpp"

#include <Windows.h>

#include <cstdint>
#include <string>

namespace qiv::gpu_worker {

// Runs the out-of-process sandboxed GPU worker loop inside qiv_gpu_worker.exe:
// hosts AngleBackend, VulkanBackend, RenderThread(s), TextureTranscoder, and
// IPC-brokered ShaderDiskCache with zero direct filesystem writes.
[[nodiscard]] int run_gpu_worker_process(const std::wstring& pipe_name) noexcept;

} // namespace qiv::gpu_worker
