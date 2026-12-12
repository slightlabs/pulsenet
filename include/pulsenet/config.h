// Pulse: platform, compiler and language-level configuration.
// Every public header includes this file first.
#pragma once

// ---------------------------------------------------------------------------
// C++ language level. MSVC reports the real level in _MSVC_LANG only.
// ---------------------------------------------------------------------------
#if defined(_MSVC_LANG)
#  define PULSE_CPLUSPLUS _MSVC_LANG
#else
#  define PULSE_CPLUSPLUS __cplusplus
#endif

#if PULSE_CPLUSPLUS < 201103L
#  error "Pulse requires C++11 or later"
#endif

#if PULSE_CPLUSPLUS >= 201703L
#  define PULSE_HAS_CXX17 1
#else
#  define PULSE_HAS_CXX17 0
#endif

// ---------------------------------------------------------------------------
// Platform
// ---------------------------------------------------------------------------
#if defined(_WIN32)
#  define PULSE_PLATFORM_WINDOWS 1
#elif defined(__APPLE__)
#  define PULSE_PLATFORM_MACOS 1
#elif defined(__FreeBSD__)
#  define PULSE_PLATFORM_FREEBSD 1
#elif defined(__linux__)
#  define PULSE_PLATFORM_LINUX 1
#else
#  error "Unsupported platform: Pulse supports Linux, macOS, FreeBSD and Windows"
#endif

#if !defined(PULSE_PLATFORM_WINDOWS)
#  define PULSE_PLATFORM_POSIX 1
#endif

// ---------------------------------------------------------------------------
// Symbol visibility.
//   PULSE_BUILDING_DLL : set while compiling the shared library
//   PULSE_STATIC       : set by consumers (and the static build) on Windows
// ---------------------------------------------------------------------------
#if defined(PULSE_PLATFORM_WINDOWS)
#  if defined(PULSE_STATIC)
#    define PULSE_API
#  elif defined(PULSE_BUILDING_DLL)
#    define PULSE_API __declspec(dllexport)
#  else
#    define PULSE_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) && __GNUC__ >= 4
#  define PULSE_API __attribute__((visibility("default")))
#else
#  define PULSE_API
#endif

// ---------------------------------------------------------------------------
// Attributes that exist only in newer standards (see the C++11 compatibility
// table in docs/requirements.md).
// ---------------------------------------------------------------------------
#if PULSE_HAS_CXX17
#  define PULSE_NODISCARD [[nodiscard]]
#  define PULSE_UNUSED [[maybe_unused]]
#elif defined(__GNUC__)
#  define PULSE_NODISCARD __attribute__((warn_unused_result))
#  define PULSE_UNUSED __attribute__((unused))
#else
#  define PULSE_NODISCARD
#  define PULSE_UNUSED
#endif

// Exceptions may be disabled (PF-12); errors are then reported through
// std::error_code only and fatal setup failures abort.
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#  define PULSE_HAS_EXCEPTIONS 1
#else
#  define PULSE_HAS_EXCEPTIONS 0
#endif

#if defined(__GNUC__)
#  define PULSE_LIKELY(x) __builtin_expect(!!(x), 1)
#  define PULSE_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define PULSE_LIKELY(x) (x)
#  define PULSE_UNLIKELY(x) (x)
#endif
