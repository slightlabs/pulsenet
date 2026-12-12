#include <doctest/doctest.h>

#include "pulsenet/error.h"

#include <cerrno>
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
