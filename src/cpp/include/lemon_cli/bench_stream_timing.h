#pragma once

#include <chrono>
#include <cstddef>
#include <optional>

namespace lemon_cli {

class BenchStreamTiming {
public:
    using TimePoint = std::chrono::steady_clock::time_point;

    void record_output(std::size_t bytes, TimePoint received) {
        if (bytes == 0) return;
        if (!first_) first_ = received;
        if (received == *first_) first_read_bytes_ += bytes;
        last_ = received;
        output_bytes_ += bytes;
    }

    std::optional<double> ttft_ms(TimePoint start) const {
        if (!first_) return std::nullopt;
        return std::chrono::duration<double, std::milli>(*first_ - start).count();
    }

    double decode_tps(int completion_tokens) const {
        if (!first_ || last_ - *first_ < std::chrono::milliseconds(1) ||
            output_bytes_ <= first_read_bytes_ || completion_tokens <= 0)
            return 0.0;
        const auto decode_ms = std::chrono::duration<double, std::milli>(last_ - *first_).count();
        const auto later_fraction = static_cast<double>(output_bytes_ - first_read_bytes_) / output_bytes_;
        return completion_tokens * later_fraction * 1000.0 / decode_ms;
    }

private:
    std::optional<TimePoint> first_;
    TimePoint last_{};
    std::size_t output_bytes_ = 0;
    std::size_t first_read_bytes_ = 0;
};

inline double bench_prefill_tps(int uncached_tokens, double prefill_ms) {
    return uncached_tokens > 0 && prefill_ms > 0 ? uncached_tokens * 1000.0 / prefill_ms : 0.0;
}

} // namespace lemon_cli
