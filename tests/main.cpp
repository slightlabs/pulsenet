// Test runner entry point. doctest supports C++11 (NF-03).
//
// MSVC debug builds (-MDd) run under the CRT debug heap (NF-09): it checks
// the heap's integrity every 128 allocations and fails the run if memory
// allocated while the tests ran is still allocated afterwards.
#if defined(_MSC_VER) && defined(_DEBUG)

#  define DOCTEST_CONFIG_IMPLEMENT
#  include <doctest/doctest.h>

#  include <crtdbg.h>
#  include <cstdio>
#  include <cstdlib>

int main(int argc, char** argv) {
    // Report to stderr instead of opening a dialog box.
    const int kinds[] = {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT};
    for (int i = 0; i < 3; ++i) {
        _CrtSetReportMode(kinds[i], _CRTDBG_MODE_FILE);
        _CrtSetReportFile(kinds[i], _CRTDBG_FILE_STDERR);
    }
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_CHECK_EVERY_128_DF);

    int result;
    _CrtMemState before, after, difference;
    _CrtMemCheckpoint(&before);
    {
        doctest::Context context(argc, argv);
        result = context.run();
    }
    _CrtMemCheckpoint(&after);
    if (!_CrtCheckMemory()) {
        std::fprintf(stderr, "debug heap: heap corruption detected\n");
        return 98;
    }
    if (_CrtMemDifference(&difference, &before, &after) && difference.lCounts[_NORMAL_BLOCK] > 0) {
        std::fprintf(stderr, "debug heap: %ld blocks (%lu bytes) allocated by the tests were not freed\n",
                     static_cast<long>(difference.lCounts[_NORMAL_BLOCK]),
                     static_cast<unsigned long>(difference.lSizes[_NORMAL_BLOCK]));
        _CrtMemDumpAllObjectsSince(&before);
        return 99;
    }
    return result;
}

#else

#  define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#  include <doctest/doctest.h>

#endif
