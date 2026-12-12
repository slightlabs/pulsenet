#include <doctest/doctest.h>

#include "pulsenet/byte_view.h"

#include <string>

TEST_CASE("default ByteView is empty") {
    pulse::ByteView v;
    CHECK(v.empty());
    CHECK(v.size() == 0);
}

TEST_CASE("ByteView from string, C string and pointer + size") {
    std::string s = "hello";
    pulse::ByteView a(s);
    pulse::ByteView b("hello");
    pulse::ByteView c(s.data(), 5);
    CHECK(a.size() == 5);
    CHECK(a == b);
    CHECK(b == c);
    CHECK(a[0] == 'h');
    CHECK(a.toString() == "hello");
}

TEST_CASE("ByteView::substr clamps to the view") {
    pulse::ByteView v("abcdef");
    CHECK(v.substr(2, 3).toString() == "cde");
    CHECK(v.substr(4).toString() == "ef");
    CHECK(v.substr(10).empty());
    CHECK(v.substr(5, 100).toString() == "f");
}

#if PULSE_HAS_CXX17
TEST_CASE("ByteView converts from std::string_view at C++17") {
    std::string_view sv = "abc";
    pulse::ByteView v = sv;
    CHECK(v.size() == 3);
}
#endif
