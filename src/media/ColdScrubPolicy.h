#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace tfv {
// Worker-only policy. A newer pointer target does not extend the deadline.
class ColdScrubPolicy {
  public:
    using Clock = std::chrono::steady_clock;

    Clock::time_point deadline(std::uint64_t epoch, bool fine) const {
        if (fine || !m_hasStarted || epoch != m_epoch)
            return Clock::time_point::min();
        return m_started + std::chrono::microseconds(m_intervalUs);
    }
    void start(std::uint64_t epoch, Clock::time_point now) {
        m_epoch = epoch;
        m_started = now;
        m_hasStarted = true;
    }
    void observe(Clock::duration elapsed) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        const auto sample = std::clamp<std::int64_t>(us, 0, MaxIntervalUs);
        m_decodeUs = m_decodeUs == 0 ? sample : (m_decodeUs + sample) / 2;
        // Leave a short gap after a moderately costly decode. Slow decodes
        // already pace themselves once they exceed the maximum interval.
        m_intervalUs = std::clamp(m_decodeUs * 5 / 4, MinIntervalUs, MaxIntervalUs);
    }

  private:
    static constexpr std::int64_t MinIntervalUs = 16'000, MaxIntervalUs = 80'000;
    std::int64_t m_decodeUs = 0, m_intervalUs = MinIntervalUs;
    std::uint64_t m_epoch = 0;
    Clock::time_point m_started{};
    bool m_hasStarted = false;
};
} // namespace tfv
