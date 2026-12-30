// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "gpu_worker/worker_runtime.hpp"

#include <Windows.h>

#include <cstdio>
#include <string>

int wmain(int argc, wchar_t** argv) {
    // Suppress Windows crash/WER popups in the headless worker so supervisor detects exit cleanly.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    std::wstring pipe_name;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring_view(argv[i]) == L"--pipe" && i + 1 < argc) {
            pipe_name = argv[++i];
        }
    }
    if (pipe_name.empty()) {
        std::fputs("[QivGpuWorker] missing --pipe <name>\n", stderr);
        return 1;
    }
    return qiv::gpu_worker::run_gpu_worker_process(pipe_name);
}
