#include "lemon_cli/bench_stream_timing.h"

#include <chrono>
#include <cstdio>

int main() {
    using lemon_cli::BenchStreamTiming;
    using lemon_cli::bench_prefill_tps;
    using namespace std::chrono;

    int failures = 0;
    auto check = [&](bool ok, const char* message) {
        if (!ok) {
            std::fprintf(stderr, "%s\n", message);
            ++failures;
        }
    };

    const BenchStreamTiming::TimePoint start{};
    const auto first = start + milliseconds(250);
    BenchStreamTiming timing;
    timing.record_output(0, start);
    check(!timing.ttft_ms(start), "No output must not produce TTFT");
    timing.record_output(8, first);
    timing.record_output(4, first);
    check(timing.ttft_ms(start) == 250.0, "TTFT must be 250 ms");
    check(bench_prefill_tps(40, timing.ttft_ms(start).value_or(0.0)) == 160.0,
          "40 uncached tokens over 250 ms must yield 160 tok/s");
    check(timing.decode_tps(20) == 0.0, "One receive timestamp must not produce decode TPS");
    timing.record_output(4, first + milliseconds(250));
    timing.record_output(0, first + seconds(1));
    check(timing.decode_tps(20) == 20.0, "Five later tokens over 250 ms must yield 20 tok/s");
    check(timing.decode_tps(1) == 0.0, "One completion token must not produce decode TPS");
    check(timing.decode_tps(0) == 0.0, "No reported tokens must not produce decode TPS");

    BenchStreamTiming fast_timing;
    fast_timing.record_output(8, first);
    fast_timing.record_output(4, first + microseconds(999));
    check(fast_timing.decode_tps(20) == 0.0, "Arrivals less than 1 ms apart must not produce decode TPS");
    fast_timing.record_output(4, first + milliseconds(1));
    check(fast_timing.decode_tps(20) == 10000.0, "Arrivals 1 ms apart must produce decode TPS");
    return failures == 0 ? 0 : 1;
}
