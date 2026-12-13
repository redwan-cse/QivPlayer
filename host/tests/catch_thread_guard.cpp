// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Catch2 event listener and Windows/CRT failure guard for qiv_host_tests:
//   1. Suppresses Windows error / Debug CRT modal dialogs so assert(), abort(),
//      invalid-parameter, and pure-virtual errors print to stderr and exit fast.
//   2. Records the active test thread in testCaseStarting() and terminates
//      immediately with diagnostics on stderr if any Catch2 assertion macro
//      executes off the active test thread (prevents Catch2 v3.7.1 unlocked
//      m_redirectActive races and uncaught-exception worker aborts).

#include <catch2/catch_test_case_info.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <crtdbg.h>
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include <mutex>
#include <string>

namespace {

void __cdecl qiv_invalid_parameter_handler(
    const wchar_t* expression,
    const wchar_t* function,
    const wchar_t* file,
    unsigned int line,
    uintptr_t /*reserved*/) {
    std::fwprintf(
        stderr,
        L"\n[QivTestGuard] FATAL: CRT invalid parameter handler invoked\n"
        L"  expression: %ls\n"
        L"  function: %ls\n"
        L"  location: %ls:%u\n",
        expression != nullptr ? expression : L"<unknown>",
        function != nullptr ? function : L"<unknown>",
        file != nullptr ? file : L"<unknown>",
        line);
    std::fflush(stderr);
    std::_Exit(3);
}

void __cdecl qiv_purecall_handler() {
    std::fprintf(stderr, "\n[QivTestGuard] FATAL: CRT pure virtual call handler invoked\n");
    std::fflush(stderr);
    std::_Exit(3);
}

void configure_no_dialog_crt() {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    (void)_set_error_mode(_OUT_TO_STDERR);
    (void)_set_abort_behavior(0u, _CALL_REPORTFAULT);
    (void)_set_invalid_parameter_handler(&qiv_invalid_parameter_handler);
    (void)_set_purecall_handler(&qiv_purecall_handler);
#if defined(_DEBUG)
    (void)_CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    (void)_CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    (void)_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    (void)_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    (void)_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    (void)_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
}

struct EarlyNoDialogCrtInit {
    EarlyNoDialogCrtInit() { configure_no_dialog_crt(); }
};

const EarlyNoDialogCrtInit g_early_no_dialog_crt_init{};

class QivTestThreadGuardListener final : public Catch::EventListenerBase {
public:
    using Catch::EventListenerBase::EventListenerBase;

    static std::string getDescription() {
        return "Terminates fast on off-thread Catch2 assertions and suppresses CRT/Windows dialogs";
    }

    void testRunStarting(Catch::TestRunInfo const& /*testRunInfo*/) override {
        configure_no_dialog_crt();
        run_tid_.store(GetCurrentThreadId(), std::memory_order_release);
    }

    void testCaseStarting(Catch::TestCaseInfo const& testInfo) override {
        {
            std::lock_guard lock(name_mutex_);
            active_test_name_ = testInfo.name;
        }
        active_test_tid_.store(GetCurrentThreadId(), std::memory_order_release);
    }

    void testCaseEnded(Catch::TestCaseStats const& /*testCaseStats*/) override {
        active_test_tid_.store(0u, std::memory_order_release);
        {
            std::lock_guard lock(name_mutex_);
            active_test_name_.clear();
        }
    }

    void assertionStarting(Catch::AssertionInfo const& assertionInfo) override {
        const DWORD caller_tid = GetCurrentThreadId();
        const DWORD active_tid = active_test_tid_.load(std::memory_order_acquire);
        const DWORD expected_tid =
            (active_tid != 0u) ? active_tid : run_tid_.load(std::memory_order_acquire);
        if (expected_tid != 0u && caller_tid != expected_tid) {
            std::lock_guard lock(name_mutex_);
            const char* test_name =
                active_test_name_.empty() ? "<outside TEST_CASE>" : active_test_name_.c_str();
            const char* file =
                assertionInfo.lineInfo.file != nullptr ? assertionInfo.lineInfo.file : "<unknown>";
            const auto macro = assertionInfo.macroName;
            const auto expr = assertionInfo.capturedExpression;
            std::fprintf(
                stderr,
                "\n[QivTestThreadGuard] FATAL: Catch2 macro invoked off test thread!\n"
                "  macro: %.*s\n"
                "  location: %s:%zu\n"
                "  expression: %.*s\n"
                "  test: %s\n"
                "  caller_tid=%lu expected_tid=%lu\n",
                static_cast<int>(macro.size()), macro.data(),
                file, assertionInfo.lineInfo.line,
                static_cast<int>(expr.size()), expr.data(),
                test_name,
                static_cast<unsigned long>(caller_tid),
                static_cast<unsigned long>(expected_tid));
            std::fflush(stderr);
            std::_Exit(2);
        }
    }

private:
    std::atomic<DWORD> run_tid_{0u};
    std::atomic<DWORD> active_test_tid_{0u};
    std::mutex name_mutex_;
    std::string active_test_name_;
};

} // namespace

CATCH_REGISTER_LISTENER(QivTestThreadGuardListener)
