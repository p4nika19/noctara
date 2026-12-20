#define DOCTEST_CONFIG_IMPLEMENT
#include "Doctest.hpp"

#include "core/LsanSuppressions.hpp"

#include <QApplication>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>

#ifdef _WIN32
#include <array>
#include <cstdint>
// clang-format off
#include <windows.h>
#include <dbghelp.h>
#include <objbase.h>
// clang-format on

namespace {

// Under QT_QPA_PLATFORM=offscreen Qt does not call OleInitialize() on the main thread, so a later
// CoUninitialize() inside QtMultimedia/WASAPI drops the thread's COM refcount to 0 and unloads
// Windows.Globalization.dll out from under Qt6Core's cached WinRT GlobalizationPreferences factory.
struct ComApartmentGuard {
    bool initialized = false;
    ComApartmentGuard() { initialized = SUCCEEDED(::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
    ~ComApartmentGuard()
    {
        if (initialized) {
            ::CoUninitialize();
        }
    }
    ComApartmentGuard(const ComApartmentGuard&) = delete;
    ComApartmentGuard& operator=(const ComApartmentGuard&) = delete;
    ComApartmentGuard(ComApartmentGuard&&) = delete;
    ComApartmentGuard& operator=(ComApartmentGuard&&) = delete;
};

struct ActiveTest {
    const char* file = "";
    unsigned line = 0;
    const char* name = "";
};

ActiveTest g_activeTest;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

struct ActiveTestListener : doctest::IReporter {
    explicit ActiveTestListener(const doctest::ContextOptions&) {}
    void report_query(const doctest::QueryData&) override {}
    void test_run_start() override {}
    void test_run_end(const doctest::TestRunStats&) override {}
    void test_case_start(const doctest::TestCaseData& in) override
    {
        g_activeTest = {in.m_file.c_str(), in.m_line, in.m_name};
    }
    void test_case_reenter(const doctest::TestCaseData& in) override
    {
        g_activeTest = {in.m_file.c_str(), in.m_line, in.m_name};
    }
    void test_case_end(const doctest::CurrentTestCaseStats&) override { g_activeTest = {}; }
    void test_case_exception(const doctest::TestCaseException&) override {}
    void subcase_start(const doctest::SubcaseSignature&) override {}
    void subcase_end() override {}
    void log_assert(const doctest::AssertData&) override {}
    void log_message(const doctest::MessageData&) override {}
    void test_case_skipped(const doctest::TestCaseData&) override {}
};

REGISTER_LISTENER("win_crash_tracker", 1, ActiveTestListener);

void printFrame(int index, void* address)
{
    HMODULE module = nullptr;
    std::array<char, MAX_PATH> path{};
    std::uintptr_t offset = 0;
    if (::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             static_cast<LPCSTR>(address), &module) != 0 &&
        module != nullptr) {
        (void)::GetModuleFileNameA(module, path.data(), static_cast<DWORD>(path.size()));
        offset = reinterpret_cast<std::uintptr_t>(address) - reinterpret_cast<std::uintptr_t>(module);
    }
    alignas(SYMBOL_INFO) std::array<char, sizeof(SYMBOL_INFO) + 256> symBuf{};
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf.data());
    sym->SizeOfStruct = static_cast<ULONG>(sizeof(SYMBOL_INFO));
    sym->MaxNameLen = 255;
    DWORD64 displacement = 0;
    const bool hasSym =
        ::SymFromAddr(::GetCurrentProcess(), static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(address)),
                      &displacement, sym) != 0;
    if (hasSym) {
        (void)std::fprintf(stderr, "  #%02d %s+0x%llx (%s+0x%llx) (%p)\n", index,
                           path[0] != '\0' ? path.data() : "<unknown>", static_cast<unsigned long long>(offset),
                           sym->Name, static_cast<unsigned long long>(displacement), address);
    } else {
        (void)std::fprintf(stderr, "  #%02d %s+0x%llx (%p)\n", index, path[0] != '\0' ? path.data() : "<unknown>",
                           static_cast<unsigned long long>(offset), address);
    }
}

LONG WINAPI unhandledExceptionHandler(EXCEPTION_POINTERS* info)
{
    (void)::SymInitialize(::GetCurrentProcess(), nullptr, TRUE);
    const DWORD code = info != nullptr && info->ExceptionRecord != nullptr ? info->ExceptionRecord->ExceptionCode : 0;
    void* addr =
        info != nullptr && info->ExceptionRecord != nullptr ? info->ExceptionRecord->ExceptionAddress : nullptr;
    (void)std::fprintf(stderr, "\nUNHANDLED EXCEPTION 0x%08lx at %p during %s:%u \"%s\"\n",
                       static_cast<unsigned long>(code), addr, g_activeTest.file, g_activeTest.line, g_activeTest.name);
    if (addr != nullptr) {
        printFrame(0, addr);
    }
    std::array<void*, 24> frames{};
    const USHORT captured = ::CaptureStackBackTrace(0, static_cast<ULONG>(frames.size()), frames.data(), nullptr);
    for (USHORT i = 0; i < captured; ++i) {
        printFrame(static_cast<int>(i) + 1, frames[i]);
    }
    (void)std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace
#endif

// One Qt application (offscreen platform) for the whole run, so Qt-dependent tests can use
// event loops, fonts, QTest keyboard/mouse helpers (which expect QApplication when QtWidgets is linked),
// and the scene graph's software backend.
int main(int argc, char** argv)
{
    (void)std::setvbuf(stdout, nullptr, _IONBF, 0);
    (void)std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;
#ifdef _WIN32
    ::SetUnhandledExceptionFilter(&unhandledExceptionHandler);
    const ComApartmentGuard comApartment;
#endif
    // Mock servers write to sockets the client may already have closed.
#ifdef SIGPIPE
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
    (void)std::signal(SIGPIPE, SIG_IGN);
#pragma clang diagnostic pop
#endif
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    if (!qEnvironmentVariableIsSet("QT_QUICK_BACKEND")) {
        qputenv("QT_QUICK_BACKEND", "software");
    }
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("noctara-tests"));

    doctest::Context context(argc, argv);
    return context.run();
}
