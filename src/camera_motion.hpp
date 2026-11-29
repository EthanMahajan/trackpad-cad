#pragma once

#include "gesture_engine.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace cad {

constexpr std::uint64_t stale_input_us = 45'000;

class BatchLatency {
public:
    void record(std::uint64_t elapsed) {
        samples_[next_] = elapsed;
        next_ = (next_ + 1) % samples_.size();
        count_ = std::min(samples_.size(), count_ + 1);
        peak_ = std::max(peak_, elapsed);
    }
    std::uint64_t peak() const { return peak_; }
    std::uint64_t p95() const {
        if (!count_) return 0;
        auto sorted = samples_;
        const auto index = (95 * count_ + 99) / 100 - 1;
        std::nth_element(sorted.begin(), sorted.begin() + index, sorted.begin() + count_);
        return sorted[index];
    }
private:
    std::array<std::uint64_t, 128> samples_{};
    std::size_t count_{}, next_{};
    std::uint64_t peak_{};
};

constexpr std::uint64_t initial_camera_cost = 8'334;
constexpr std::uint64_t maximum_camera_cost = 20'000;

constexpr std::uint64_t update_camera_cost(std::uint64_t estimate, std::uint64_t elapsed) {
    // A cold redraw or model rebuild can make one callback much slower than
    // the following frames. Bound its influence while adapting to sustained load.
    return (3 * estimate + std::min(elapsed, maximum_camera_cost)) / 4;
}

// Leave Fusion time to process new input between full viewport redraws.
constexpr std::uint64_t camera_interval(std::uint64_t refresh_cost) {
    return std::clamp(refresh_cost, initial_camera_cost, maximum_camera_cost) * 2;
}

constexpr std::uint64_t camera_deadline(std::uint64_t finished, std::uint64_t elapsed,
                                         std::uint64_t estimated_cost) {
    // A single slow refresh can use up the entire predicted interval.
    // Still leave the UI a chance to process input before the next redraw.
    constexpr std::uint64_t input_gap = 4'000;
    const auto interval = camera_interval(estimated_cost);
    return finished + std::max(input_gap, interval - std::min(elapsed, interval));
}

class CameraMotion {
public:
    void add(const Navigation& motion, std::uint64_t now = 0) {
        if (pending_.drag != motion.drag) {
            clear();
            pending_.drag = motion.drag;
        }
        if (empty()) {
            started_ = now;
        }
        pending_.translation.x += motion.translation.x;
        pending_.translation.y += motion.translation.y;
        if (motion.drag != Drag::orbit) {
            pending_.log_zoom += motion.log_zoom;
        }
    }
    bool expired(std::uint64_t now) const {
        return !empty() && now >= started_ && now - started_ > stale_input_us;
    }
    std::uint64_t started() const { return started_; }

    bool empty() const {
        return pending_.translation.x == 0 && pending_.translation.y == 0 && pending_.log_zoom == 0;
    }
    Navigation take() { return std::exchange(pending_, {}); }
    void clear() { pending_ = {}; }

private:
    Navigation pending_;
    std::uint64_t started_{};
};

}  // namespace cad
