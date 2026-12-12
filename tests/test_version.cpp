#include <doctest/doctest.h>

#include "pulsenet/version.h"

#include <cstring>
#include <sstream>
#include <string>

TEST_CASE("library version matches the header") {
    CHECK(std::strcmp(pulse::version(), PULSE_VERSION_STRING) == 0);
}

TEST_CASE("version string is built from the version numbers") {
    std::ostringstream expected;
    expected << PULSE_VERSION_MAJOR << '.' << PULSE_VERSION_MINOR << '.' << PULSE_VERSION_PATCH;
    CHECK(expected.str() == std::string(PULSE_VERSION_STRING));
}
