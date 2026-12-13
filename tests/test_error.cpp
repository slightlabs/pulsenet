#include <doctest/doctest.h>

#include "pulsenet/error.h"

#include <algorithm>
#include <cerrno>
#include <ios>
#include <string>
#include <vector>
#include <system_error>

TEST_CASE("pulse::error converts to std::error_code") {
    std::error_code ec = pulse::error::not_supported;
    CHECK(static_cast<bool>(ec));
    CHECK((ec.category() == pulse::errorCategory()));
    CHECK(std::string(ec.category().name()) == "pulsenet");
    CHECK_FALSE(ec.message().empty());
}

TEST_CASE("pulse errors match portable conditions") {
    CHECK((std::error_code(pulse::error::not_supported) == pulse::errc::not_supported));
    CHECK((std::error_code(pulse::error::connect_timeout) == pulse::errc::timed_out));
    CHECK((std::error_code(pulse::error::not_connected) != pulse::errc::connection_reset));
}

TEST_CASE("errno codes match portable conditions") {
    CHECK((std::error_code(ECONNRESET, std::generic_category()) == pulse::errc::connection_reset));
    CHECK((std::error_code(ECONNREFUSED, std::generic_category()) == pulse::errc::connection_refused));
    CHECK((std::error_code(ETIMEDOUT, std::generic_category()) == pulse::errc::timed_out));
    CHECK((std::error_code(EADDRINUSE, std::generic_category()) == pulse::errc::address_in_use));
    CHECK((std::error_code(ECONNRESET, std::generic_category()) != pulse::errc::timed_out));
}

#if !defined(_WIN32)
TEST_CASE("POSIX system errors match portable conditions") {
    CHECK((std::error_code(ECONNRESET, std::system_category()) == pulse::errc::connection_reset));
    CHECK((std::error_code(ECONNABORTED, std::system_category()) == pulse::errc::connection_aborted));
}
#else
TEST_CASE("Winsock errors match portable conditions") {
    CHECK((std::error_code(10054, std::system_category()) == pulse::errc::connection_reset)); // WSAECONNRESET
    CHECK((std::error_code(10060, std::system_category()) == pulse::errc::timed_out));        // WSAETIMEDOUT
}
#endif

TEST_CASE("every pulse error and condition has its own message") {
    std::vector<std::string> seen;
    for (int v = 1; v <= static_cast<int>(pulse::error::invalid_frame); ++v) {
        const std::string m = std::error_code(v, pulse::errorCategory()).message();
        CHECK_FALSE(m.empty());
        CHECK(std::find(seen.begin(), seen.end(), m) == seen.end());
        seen.push_back(m);
    }
    CHECK(std::error_code(999, pulse::errorCategory()).message() == "unknown pulse error");

    seen.clear();
    CHECK(std::string(pulse::errcCategory().name()) == "pulsenet.errc");
    for (int v = 1; v <= static_cast<int>(pulse::errc::not_supported); ++v) {
        const std::string m = pulse::errcCategory().message(v);
        CHECK(std::find(seen.begin(), seen.end(), m) == seen.end());
        seen.push_back(m);
    }
    CHECK(pulse::errcCategory().message(999) == "unknown pulse condition");
}

TEST_CASE("portable conditions: the remaining codes") {
    CHECK((std::error_code(ECONNABORTED, std::generic_category()) == pulse::errc::connection_aborted));
    CHECK((std::error_code(EOPNOTSUPP, std::generic_category()) == pulse::errc::not_supported));
    CHECK((std::error_code(pulse::error::idle_timeout) != pulse::errc::not_supported));
    CHECK((std::error_code(ENOENT, std::generic_category()) != pulse::errc::connection_reset));
    // A condition never matches an unrelated category.
#if !defined(__GLIBCXX__) || defined(_GLIBCXX_USE_CXX11_ABI) // libstdc++ before GCC 5 lacks iostream_category
    CHECK_FALSE(pulse::errcCategory().equivalent(std::error_code(1, std::iostream_category()), 1));
#endif
}
