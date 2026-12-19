// Test runner entry point. doctest supports C++11 (NF-03).
//
// MSVC debug builds (-MDd) run under the CRT debug heap (NF-09): it checks
// the heap's integrity every 128 allocations and after the run, and at exit,
// once static objects are destroyed, any block still allocated fails the run.
//
// One exception. doctest keeps two thread_local vectors, and MSVC constructs
// them in every thread of the process, those Windows starts for itself
// included. A thread still alive at exit has not destroyed them, so the debug
// records of the two vectors (two pointers each) are reported. Up to two
// blocks of exactly that size per living thread are therefore no leak.
#if defined(_MSC_VER) && defined(_DEBUG)

#  define DOCTEST_CONFIG_IMPLEMENT
#  include <doctest/doctest.h>

#  include <crtdbg.h>
#  include <cstdio>
#  include <cstdlib>
#  include <cstring>
#  include <windows.h>
// After <windows.h>:
#  include <tlhelp32.h>

namespace {

bool leaksReported = false;
unsigned blocks = 0;        // blocks in the leak report,
unsigned vectorRecords = 0; // and those the size of a vector's debug record

// Other threads alive when main() returned. The report comes later, when
// Windows has already ended them (without running their destructors).
unsigned threadsAtExit = 0;

// Threads of this process other than the calling one.
unsigned otherThreads() {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    unsigned count = 0;
    THREADENTRY32 entry;
    entry.dwSize = sizeof entry;
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != GetCurrentThreadId()) ++count;
    }
    CloseHandle(snapshot);
    return count;
}

DWORD WINAPI idleThread(void* started) {
    SetEvent(static_cast<HANDLE>(started));
    Sleep(INFINITE);
    return 0;
}

void writeError(const char* text) {
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
}

// The CRT prints its exit-time leak report line by line through this hook.
// Let each line through to stderr, then end the process with an error once
// the report is complete: by then main() has returned its own exit code.
int __cdecl reportHook(int, char* message, int*) {
    if (message == nullptr) return FALSE;
    if (std::strstr(message, "Detected memory leaks") != nullptr) leaksReported = true;
    if (leaksReported && std::strstr(message, " bytes long") != nullptr) {
        char recordSize[32];
        std::snprintf(recordSize, sizeof recordSize, ", %u bytes long", static_cast<unsigned>(2 * sizeof(void*)));
        ++blocks;
        if (std::strstr(message, recordSize) != nullptr) ++vectorRecords;
    }
    if (leaksReported && std::strstr(message, "Object dump complete") != nullptr) {
        // stdio is closed by now; write to the handle itself.
        writeError("Object dump complete.\n");
        if (blocks != 0 && blocks == vectorRecords && blocks <= 2 * threadsAtExit) {
            writeError("debug heap: only thread_local vectors of threads still alive\n");
            return FALSE;
        }
        writeError("debug heap: memory still allocated at exit\n");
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

    // CI sets this to prove that a thread alive at exit does not.
    const char* idle = std::getenv("PULSE_TEST_IDLE_THREAD");
    if (idle != nullptr && *idle == '1') {
        const HANDLE started = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        const HANDLE thread = CreateThread(nullptr, 0, idleThread, started, 0, nullptr);
        if (thread != nullptr) WaitForSingleObject(started, INFINITE);
    }

    int result;
    {
        doctest::Context context(argc, argv);
        result = context.run();
    }
    if (!_CrtCheckMemory()) {
        std::fprintf(stderr, "debug heap: heap corruption detected\n");
        return 98;
    }
    threadsAtExit = otherThreads();
    return result;
}

#else

#  define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#  include <doctest/doctest.h>

#endif
