#include "pulsenet/log.h"

#include "detail/log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

namespace pulse {

namespace {

// Level first, so the common case (disabled) never touches the mutex.
std::atomic<int> gLevel(static_cast<int>(LogLevel::Off));

struct SinkSlot {
    std::mutex mutex;
    std::shared_ptr<LogSink> sink; // replaced whole; callers keep their copy alive
};

// Never destroyed, since logging may run during exit; built in static
// storage rather than on the heap, so leak checkers see nothing to report.
SinkSlot& slot() {
    static std::aligned_storage<sizeof(SinkSlot), alignof(SinkSlot)>::type storage;
    static SinkSlot* s = new (&storage) SinkSlot();
    return *s;
}

std::shared_ptr<LogSink> currentSink() {
    SinkSlot& s = slot();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.sink;
}

void deliver(LogLevel level, const char* component, const char* text, std::size_t length) {
    std::shared_ptr<LogSink> sink = currentSink();
    if (!sink || !*sink) return;
    LogRecord r;
    r.level = level;
    r.component = component;
    r.message = text;
    r.length = length;
#if PULSE_HAS_EXCEPTIONS
    try {
        (*sink)(r);
    } catch (...) { // NOLINT(bugprone-empty-catch)
        // A failing sink must not take the event loop down with it.
    }
#else
    (*sink)(r);
#endif
}

void vlog(LogLevel level, const char* component, const char* format, va_list args) {
    char buf[512];
    const int n = std::vsnprintf(buf, sizeof buf, format, args);
    if (n < 0) return;
    std::size_t length = static_cast<std::size_t>(n);
    if (length >= sizeof buf) { // truncated: mark it
        length = sizeof buf - 1;
        buf[length - 3] = buf[length - 2] = buf[length - 1] = '.';
    }
    deliver(level, component, buf, length);
}

} // namespace

void setLogSink(LogSink sink, LogLevel minLevel) {
    const bool off = !sink || minLevel == LogLevel::Off;
    std::shared_ptr<LogSink> next = off ? std::shared_ptr<LogSink>() : std::make_shared<LogSink>(std::move(sink));
    std::shared_ptr<LogSink> previous; // destroyed outside the lock
    {
        SinkSlot& s = slot();
        std::lock_guard<std::mutex> lock(s.mutex);
        previous = std::move(s.sink);
        s.sink = std::move(next);
        gLevel.store(static_cast<int>(off ? LogLevel::Off : minLevel), std::memory_order_release);
    }
}

void setLogLevel(LogLevel minLevel) noexcept {
    SinkSlot& s = slot();
    std::lock_guard<std::mutex> lock(s.mutex);
    gLevel.store(static_cast<int>(s.sink ? minLevel : LogLevel::Off), std::memory_order_release);
}

LogLevel logLevel() noexcept { return static_cast<LogLevel>(gLevel.load(std::memory_order_relaxed)); }

bool logEnabled(LogLevel level) noexcept {
    return level != LogLevel::Off && static_cast<int>(level) >= gLevel.load(std::memory_order_relaxed);
}

const char* logLevelName(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Trace: return "trace";
    case LogLevel::Debug: return "debug";
    case LogLevel::Info: return "info";
    case LogLevel::Warn: return "warn";
    case LogLevel::Error: return "error";
    case LogLevel::Off: return "off";
    }
    return "?";
}

LogSink stderrLogSink() {
    return [](const LogRecord& r) {
        // One fprintf per record keeps lines from different threads whole.
        std::fprintf(stderr, "pulse [%s] %s: %.*s\n", logLevelName(r.level), r.component, static_cast<int>(r.length),
                     r.message);
    };
}

void logf(LogLevel level, const char* component, const char* format, ...) {
    if (!logEnabled(level)) return;
    va_list args;
    va_start(args, format);
    vlog(level, component, format, args);
    va_end(args);
}

namespace detail {

void logText(LogLevel level, const char* component, const char* format, ...) {
    va_list args;
    va_start(args, format);
    vlog(level, component, format, args);
    va_end(args);
}

bool haveLogSink() {
    std::shared_ptr<LogSink> sink = currentSink();
    return sink && *sink;
}

} // namespace detail

} // namespace pulse
