#pragma once

#include <cmath>
#include <cstdint>
#include <limits>

namespace sr {

struct QpcTraceTimestamp {
    int64_t ticks = 0;
    int64_t frequency = 0;
};

// Return the absolute QPC separation in Media Foundation 100 ns units.
// A zero result denotes invalid frequency/timestamp data or an unrepresentable
// interval; callers should retain the raw QPC values for forensic analysis.
inline uint64_t qpc_delta_100ns(QpcTraceTimestamp a, QpcTraceTimestamp b) noexcept {
    if (a.frequency <= 0 || b.frequency <= 0 || a.frequency != b.frequency) return 0;

    // Unsigned subtraction preserves the full signed-int64 distance without
    // invoking signed overflow when timestamps straddle zero.
    const uint64_t delta_ticks = a.ticks >= b.ticks
        ? static_cast<uint64_t>(a.ticks) - static_cast<uint64_t>(b.ticks)
        : static_cast<uint64_t>(b.ticks) - static_cast<uint64_t>(a.ticks);
    const long double units = static_cast<long double>(delta_ticks) * 10'000'000.0L /
                              static_cast<long double>(a.frequency);
    if (!std::isfinite(units) || units < 0.0L ||
        units > static_cast<long double>(std::numeric_limits<uint64_t>::max())) {
        return 0;
    }
    return static_cast<uint64_t>(units + 0.5L);
}

} // namespace sr
