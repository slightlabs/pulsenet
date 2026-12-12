#include <doctest/doctest.h>

#include "pulsenet/function.h"

#include <memory>
#include <utility>

namespace {

struct Counted {
    explicit Counted(int* d) : destroyed(d) {}
    Counted(Counted&& o) noexcept : destroyed(o.destroyed) { o.destroyed = nullptr; }
    ~Counted() {
        if (destroyed) ++*destroyed;
    }
    int operator()() const { return 7; }
    int* destroyed;
};

struct Big {
    char payload[256];
    int operator()() const { return payload[0] + payload[255]; }
};

int addOne(int x) { return x + 1; }

} // namespace

TEST_CASE("empty Function") {
    pulse::Function<void()> f;
    CHECK_FALSE(static_cast<bool>(f));
    pulse::Function<void()> g = nullptr;
    CHECK_FALSE(static_cast<bool>(g));
    int (*nullFn)(int) = nullptr;
    pulse::Function<int(int)> h = nullFn;
    CHECK_FALSE(static_cast<bool>(h));
}

TEST_CASE("small callables are stored inline") {
    int a = 2, b = 3;
    pulse::Function<int()> f = [a, b] { return a * b; };
    CHECK(f.isInline());
    CHECK(f() == 6);

    pulse::Function<int(int)> p = &addOne;
    CHECK(p.isInline());
    CHECK(p(41) == 42);
}

TEST_CASE("large callables go to the heap and still move") {
    Big big;
    for (int i = 0; i < 256; ++i) big.payload[i] = 1;
    pulse::Function<int()> f = big;
    CHECK_FALSE(f.isInline());
    pulse::Function<int()> g = std::move(f);
    CHECK_FALSE(static_cast<bool>(f));
    CHECK(g() == 2);
}

TEST_CASE("move-only captures work") {
    std::unique_ptr<int> p(new int(5));
    int* raw = p.get();
    struct Holder {
        std::unique_ptr<int> v;
        int operator()() { return *v; }
    } holder = {std::move(p)};
    pulse::Function<int()> f = std::move(holder);
    CHECK(f() == 5);
    pulse::Function<int()> g;
    g = std::move(f);
    CHECK(g() == 5);
    CHECK(raw != nullptr);
}

TEST_CASE("each stored callable is destroyed exactly once") {
    int destroyed = 0;
    {
        pulse::Function<int()> f = Counted(&destroyed);
        CHECK(f.isInline());
        pulse::Function<int()> g = std::move(f);
        pulse::Function<int()> h;
        h = std::move(g);
        CHECK(h() == 7);
        CHECK(destroyed == 0);
    }
    CHECK(destroyed == 1);

    destroyed = 0;
    pulse::Function<int()> f = Counted(&destroyed);
    f = nullptr;
    CHECK(destroyed == 1);
    CHECK_FALSE(static_cast<bool>(f));
}

TEST_CASE("void Function discards the result; reference arguments pass through") {
    int calls = 0;
    pulse::Function<void()> f = [&calls]() -> int { return ++calls; };
    f();
    CHECK(calls == 1);

    pulse::Function<void(int&)> inc = [](int& x) { ++x; };
    int v = 1;
    inc(v);
    CHECK(v == 2);
}
