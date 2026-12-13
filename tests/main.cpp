// Test runner entry point. doctest supports C++11 (NF-03).
//
// MSVC debug builds (-MDd) run under the CRT debug heap (NF-09): it checks
// the heap's integrity every 128 allocations and after the run, and at exit,
// once static objects are destroyed, any block still allocated fails the run.
#if defined(_MSC_VER) && defined(_DEBUG)

#  define DOCTEST_CONFIG_IMPLEMENT
#  include <doctest/doctest.h>

#  include <crtdbg.h>
#  include <cstdio>
#  include <cstdlib>
#  include <cstring>
#  include <windows.h>

namespace {

bool leaksReported = false;

// The CRT prints its exit-time leak report line by line through this hook.
// Let each line through to stderr, then end the process with an error once
// the report is complete: by then main() has returned its own exit code.
int __cdecl reportHook(int, char* message, int*) {
    if (message == nullptr) return FALSE;
    if (std::strstr(message, "Detected memory leaks") != nullptr) leaksReported = true;
    if (leaksReported && std::strstr(message, "Object dump complete") != nullptr) {
        // stdio is closed by now; write to the handle itself.
        const char text[] = "Object dump complete.\ndebug heap: memory still allocated at exit\n";
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, sizeof text - 1, &written, nullptr);
        TerminateProcess(GetCurrentProcess(), 99);
    }
    return FALSE;
}

} // namespace

int main(int argc, char** argv) {
    // Report to stderr instead of opening a dialog box.
    const int kinds[] = {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT};
    for (int i = 0; i < 3; ++i) {
        _CrtSetReportMode(kinds[i], _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kinds[i], _CRTDBG_FILE_STDERR);
    }
    _CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, reportHook);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_CHECK_EVERY_128_DF | _CRTDBG_LEAK_CHECK_DF);

    // CI sets this once to prove that a leak fails the run.
    const char* leak = std::getenv("PULSE_TEST_DELIBERATE_LEAK");
    if (leak != nullptr && *leak == '1') (void)new char[24];

    int result;
    {
        doctest::Context context(argc, argv);
        result = context.run();
    }
    if (!_CrtCheckMemory()) {
        std::fprintf(stderr, "debug heap: heap corruption detected\n");
        return 98;
    }
    return result;
}

#else

#  define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#  include <doctest/doctest.h>

#endif
