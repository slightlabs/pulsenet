// Microbenchmarks with Google Benchmark (BP-10): the per-message building
// blocks, measured in isolation. The end-to-end loopback suite is
// bench/perf.cpp. Build and run with `make micro` (see bench/conanfile.txt).
#include <benchmark/benchmark.h>

#include <pulsenet/pulsenet.h>

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

namespace {

std::vector<char> payload(std::size_t size) { return std::vector<char>(size, 'x'); }

// Append a message to a Buffer and consume it, as a connection's input does.
void BM_BufferAppendRetrieve(benchmark::State& state) {
    const std::vector<char> data = payload(static_cast<std::size_t>(state.range(0)));
    pulse::Buffer buffer;
    for (auto _ : state) {
        buffer.append(data.data(), data.size());
        benchmark::DoNotOptimize(buffer.peek());
        buffer.retrieve(data.size());
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) * state.range(0));
}
BENCHMARK(BM_BufferAppendRetrieve)->Arg(64)->Arg(1024)->Arg(16 * 1024);

// Frame a payload with a 4-byte length, then take the frame back out.
void BM_LengthPrefixRoundTrip(benchmark::State& state) {
    const std::vector<char> data = payload(static_cast<std::size_t>(state.range(0)));
    const pulse::LengthPrefixCodec codec;
    pulse::Buffer buffer;
    pulse::ByteView frame;
    std::error_code ec;
    for (auto _ : state) {
        (void)codec.encode(pulse::ByteView(data.data(), data.size()), buffer);
        bool got = codec.next(buffer, frame, ec);
        benchmark::DoNotOptimize(got);
        benchmark::DoNotOptimize(frame.data());
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()));
}
BENCHMARK(BM_LengthPrefixRoundTrip)->Arg(64)->Arg(1024);

// Split a block of 64 text lines, as a line protocol's onData does.
void BM_DelimiterSplitLines(benchmark::State& state) {
    std::string block;
    for (int i = 0; i < 64; ++i) block += "GET /item/" + std::to_string(i) + " HTTP/1.1\r\n";
    const pulse::DelimiterCodec codec = pulse::DelimiterCodec::lines(1024, true);
    pulse::Buffer buffer;
    pulse::ByteView frame;
    std::error_code ec;
    for (auto _ : state) {
        buffer.append(block.data(), block.size());
        while (codec.next(buffer, frame, ec)) benchmark::DoNotOptimize(frame.data());
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()) * 64);
}
BENCHMARK(BM_DelimiterSplitLines);

// Schedule a timer and cancel it before it fires (idle timeouts, retries).
void BM_TimerScheduleCancel(benchmark::State& state) {
    pulse::EventManager loop;
    for (auto _ : state) {
        pulse::TimerHandle timer = loop.runAfter(std::chrono::seconds(60), [] {});
        (void)timer.cancel();
    }
    loop.runOnce();
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()));
}
BENCHMARK(BM_TimerScheduleCancel);

// Post a batch of tasks from the loop thread and run them (EM-05).
void BM_PostAndRun(benchmark::State& state) {
    pulse::EventManager loop;
    const int batch = static_cast<int>(state.range(0));
    long counter = 0;
    for (auto _ : state) {
        for (int i = 0; i < batch; ++i) loop.post([&counter] { ++counter; });
        loop.runOnce();
    }
    benchmark::DoNotOptimize(counter);
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()) * batch);
}
BENCHMARK(BM_PostAndRun)->Arg(1)->Arg(64);

// Parse a numeric endpoint and format it back.
void BM_EndpointParseFormat(benchmark::State& state) {
    for (auto _ : state) {
        const pulse::Endpoint endpoint("192.168.100.20", 8080);
        std::string text = endpoint.toString();
        benchmark::DoNotOptimize(text.data());
    }
}
BENCHMARK(BM_EndpointParseFormat);

} // namespace

BENCHMARK_MAIN();
