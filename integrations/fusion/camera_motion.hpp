#pragma once

#include "gesture_engine.hpp"

#include <utility>

namespace cad {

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
        return !empty() && now >= started_ && now - started_ > 45'000;
    }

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
