#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace sr {

// Bounded capture-surface ownership for the adaptive probe: one active image,
// an immutable deferred opening image, and one latest coalesced change.
template <typename Source>
class AdaptiveSourceRetention {
public:
    using Pointer = std::shared_ptr<Source>;

    bool retain_opening(Pointer source) {
        if (!source) return false;
        if (opening_ && opening_->id != source->id) return false;
        opening_ = std::move(source);
        return true;
    }

    void retain_change(Pointer source) {
        if (source) change_ = std::move(source);
    }

    Pointer find(uint64_t id) const {
        for (const auto* candidate : {&active_, &opening_, &change_}) {
            if (*candidate && (*candidate)->id == id) return *candidate;
        }
        return {};
    }

    void activate(Pointer source) {
        if (!source) return;
        active_ = source;
        if (opening_ && opening_->id == source->id) opening_.reset();
        if (change_ && change_->id == source->id) change_.reset();
    }

    void cancel_capture(uint64_t id) {
        if (opening_ && opening_->id == id) opening_.reset();
        if (change_ && change_->id == id) change_.reset();
    }

    std::vector<uint64_t> held_capture_ids() const {
        std::vector<uint64_t> result;
        for (const auto* candidate : {&active_, &opening_, &change_}) {
            if (*candidate && std::find(result.begin(), result.end(), (*candidate)->id) == result.end())
                result.push_back((*candidate)->id);
        }
        return result;
    }

    const Pointer& active() const noexcept { return active_; }
    const Pointer& opening() const noexcept { return opening_; }
    const Pointer& change() const noexcept { return change_; }

private:
    Pointer active_;
    Pointer opening_;
    Pointer change_;
};

} // namespace sr
