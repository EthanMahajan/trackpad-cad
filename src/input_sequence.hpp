#pragma once

#include <cstddef>
#include <cstdint>
#include <algorithm>

namespace cad {

// Extend the 32-bit event tick around the current system tick. Mapping from a
// fixed origin preserves sample spacing when queued messages arrive together.
constexpr std::uint64_t pointer_sample_from_ticks(std::uint32_t event, std::uint64_t current_tick,
                                                  std::uint64_t tick_origin, std::uint64_t time_origin,
                                                  std::uint64_t received) {
    const auto age_offset = static_cast<std::int32_t>(event - static_cast<std::uint32_t>(current_tick));
    const auto delta = static_cast<std::int64_t>(current_tick - tick_origin) + age_offset;
    const auto sample = static_cast<std::int64_t>(time_origin) + delta * 1000;
    return static_cast<std::uint64_t>(std::clamp<std::int64_t>(sample, 0, received));
}

// Windows can deliver raw HID before it recognizes a pointer gesture. Fusion
// can claim on the two-contact transition. SOLIDWORKS waits for pointer ownership.
struct InputSequence {
    std::size_t raw_contacts{};
    bool raw_owned{};
    bool cancelled{};

    bool can_claim_raw(std::size_t down, bool exact_view, bool pointer_owned) const {
        return !raw_owned && down == 2 &&
            (exact_view ? pointer_owned && !cancelled : raw_contacts != 2);
    }

    bool rebase_raw() {
        if (!raw_owned && cancelled) return false;
        raw_owned = false;
        raw_contacts = 0;
        return true;
    }

    void cancel() {
        cancelled = true;
        raw_owned = false;
    }
};

}  // namespace cad
