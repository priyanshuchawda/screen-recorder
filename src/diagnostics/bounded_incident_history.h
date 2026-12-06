#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace sr {

// Fixed-capacity, single-producer history for opt-in incident diagnostics.
// Snapshot/capture is intended after producer quiescence or on the producer
// thread. The disabled path only reads the flag and performs no ring writes.
template <typename Entry, std::size_t Capacity>
class BoundedIncidentHistory {
    static_assert(Capacity > 0, "incident history capacity must be positive");
    static_assert(std::is_trivially_copyable_v<Entry>,
                  "incident history entries must be trivially copyable");

public:
    struct Snapshot {
        std::array<Entry, Capacity> entries{};
        std::size_t count = 0;
        uint64_t overwritten = 0;
        uint64_t discarded_after_incident = 0;
    };

    struct FirstIncident {
        Entry event{};
        Snapshot preceding{};
        bool captured = false;
    };

    explicit BoundedIncidentHistory(bool enabled = false) noexcept : enabled_(enabled) {}

    void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
    bool enabled() const noexcept { return enabled_; }

    void clear() noexcept {
        next_ = 0;
        count_ = 0;
        overwritten_ = 0;
        discarded_after_incident_ = 0;
        first_incident_.event = {};
        first_incident_.preceding.entries.fill(Entry{});
        first_incident_.preceding.count = 0;
        first_incident_.preceding.overwritten = 0;
        first_incident_.preceding.discarded_after_incident = 0;
        first_incident_.captured = false;
    }

    void record(const Entry& entry) noexcept {
        if (!enabled_) return;
        if (first_incident_.captured) {
            ++discarded_after_incident_;
            return;
        }
        if (count_ == Capacity) ++overwritten_;
        entries_[next_] = entry;
        next_ = (next_ + 1) % Capacity;
        if (count_ < Capacity) ++count_;
    }

    Snapshot snapshot() const noexcept {
        Snapshot result{};
        snapshot_into(result);
        return result;
    }

    void snapshot_into(Snapshot& result) const noexcept {
        result.entries.fill(Entry{});
        result.count = count_;
        result.overwritten = overwritten_;
        result.discarded_after_incident = discarded_after_incident_;
        const std::size_t first = count_ == Capacity ? next_ : 0;
        for (std::size_t i = 0; i < count_; ++i)
            result.entries[i] = entries_[(first + i) % Capacity];
    }

    bool capture_first_incident(const Entry& event) noexcept {
        if (!enabled_ || first_incident_.captured) return false;
        first_incident_.event = event;
        snapshot_into(first_incident_.preceding);
        first_incident_.captured = true;
        return true;
    }

    const FirstIncident& first_incident() const noexcept { return first_incident_; }

private:
    std::array<Entry, Capacity> entries_{};
    std::size_t next_ = 0;
    std::size_t count_ = 0;
    uint64_t overwritten_ = 0;
    uint64_t discarded_after_incident_ = 0;
    bool enabled_ = false;
    FirstIncident first_incident_{};
};

} // namespace sr
