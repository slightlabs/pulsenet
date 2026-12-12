// pulse::Function: a move-only std::function replacement for hot-path
// callbacks (PF-05).
//
// - Callables up to kInlineSize bytes that are nothrow-movable are stored
//   inline: constructing, moving and destroying them never allocates.
// - Move-only callables (for example lambdas capturing std::unique_ptr) work.
// - Calling an empty Function is undefined; test it with operator bool.
#pragma once

#include "pulsenet/config.h"

#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace pulse {

namespace detail {

// std::max_align_t is missing from namespace std in GCC 4.8.
union MaxAlign {
    void* p;
    double d;
    long double ld;
    long long ll;
    void (*f)();
};

template <class R> struct InvokeAs {
    template <class F, class... A> static R call(F& f, A&&... a) { return f(std::forward<A>(a)...); }
};

// A void Function discards the callable's result, like std::function.
template <> struct InvokeAs<void> {
    template <class F, class... A> static void call(F& f, A&&... a) { f(std::forward<A>(a)...); }
};

} // namespace detail

template <class Signature> class Function;

template <class R, class... Args> class Function<R(Args...)> {
public:
    static const std::size_t kInlineSize = 6 * sizeof(void*);

    Function() noexcept : vt_(nullptr) {}
    Function(std::nullptr_t) noexcept : vt_(nullptr) {} // NOLINT: implicit by design

    template <class F, class D = typename std::decay<F>::type,
              class = typename std::enable_if<!std::is_same<D, Function>::value>::type>
    Function(F&& f) : vt_(nullptr) { // NOLINT: implicit by design
        if (!isNull(f)) init<D>(std::forward<F>(f), std::integral_constant<bool, fitsInline<D>()>());
    }

    Function(Function&& other) noexcept : vt_(nullptr) { takeFrom(other); }

    Function& operator=(Function&& other) noexcept {
        if (this != &other) {
            reset();
            takeFrom(other);
        }
        return *this;
    }

    Function& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    template <class F, class D = typename std::decay<F>::type,
              class = typename std::enable_if<!std::is_same<D, Function>::value>::type>
    Function& operator=(F&& f) {
        Function tmp(std::forward<F>(f));
        reset();
        takeFrom(tmp);
        return *this;
    }

    Function(const Function&) = delete;
    Function& operator=(const Function&) = delete;

    ~Function() { reset(); }

    explicit operator bool() const noexcept { return vt_ != nullptr; }

    R operator()(Args... args) { return vt_->invoke(&storage_, std::forward<Args>(args)...); }

    void reset() noexcept {
        if (vt_) {
            const VTable* vt = vt_;
            vt_ = nullptr;
            vt->destroy(&storage_);
        }
    }

    // True when the callable lives in the inline buffer (no heap allocation).
    bool isInline() const noexcept { return vt_ != nullptr && vt_->isInline; }

private:
    struct VTable {
        R (*invoke)(void*, Args&&...);
        void (*move)(void* dst, void* src);
        void (*destroy)(void*);
        bool isInline;
    };

    template <class F> struct InlineOps {
        static F* get(void* s) { return static_cast<F*>(s); }
        static R invoke(void* s, Args&&... a) { return detail::InvokeAs<R>::call(*get(s), std::forward<Args>(a)...); }
        static void move(void* dst, void* src) {
            ::new (dst) F(std::move(*get(src)));
            get(src)->~F();
        }
        static void destroy(void* s) { get(s)->~F(); }
        static const VTable* table() {
            static const VTable t = {&invoke, &move, &destroy, true};
            return &t;
        }
    };

    template <class F> struct HeapOps {
        static F* get(void* s) { return *static_cast<F**>(s); }
        static R invoke(void* s, Args&&... a) { return detail::InvokeAs<R>::call(*get(s), std::forward<Args>(a)...); }
        static void move(void* dst, void* src) { ::new (dst) F*(get(src)); }
        static void destroy(void* s) { delete get(s); }
        static const VTable* table() {
            static const VTable t = {&invoke, &move, &destroy, false};
            return &t;
        }
    };

    template <class F> static constexpr bool fitsInline() {
        return sizeof(F) <= kInlineSize && alignof(F) <= alignof(detail::MaxAlign) &&
               std::is_nothrow_move_constructible<F>::value;
    }

    template <class T> static bool isNull(const T&) { return false; }
    template <class T> static bool isNull(T* p) { return p == nullptr; }

    template <class D, class F> void init(F&& f, std::true_type) {
        ::new (static_cast<void*>(&storage_)) D(std::forward<F>(f));
        vt_ = InlineOps<D>::table();
    }

    template <class D, class F> void init(F&& f, std::false_type) {
        D* p = new D(std::forward<F>(f));
        ::new (static_cast<void*>(&storage_)) D*(p);
        vt_ = HeapOps<D>::table();
    }

    void takeFrom(Function& other) noexcept {
        if (other.vt_) {
            other.vt_->move(&storage_, &other.storage_);
            vt_ = other.vt_;
            other.vt_ = nullptr;
        }
    }

    typename std::aligned_storage<kInlineSize, alignof(detail::MaxAlign)>::type storage_;
    const VTable* vt_;
};

template <class R, class... Args> const std::size_t Function<R(Args...)>::kInlineSize;

} // namespace pulse
