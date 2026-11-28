#pragma once

#include "gesture_engine.hpp"

#include <utility>

namespace cad {

class CameraMotion {
public:
    void add(const Navigation& motion) {
        if (pending_.drag != motion.drag) {
            clear();
            pending_.drag = motion.drag;
        }
        pending_.translation.x += motion.translation.x;
        pending_.translation.y += motion.translation.y;
        if (motion.drag != Drag::orbit) {
            pending_.log_zoom += motion.log_zoom;
        }
    }

    bool empty() const {
        return pending_.translation.x == 0 && pending_.translation.y == 0 && pending_.log_zoom == 0;
    }
    Navigation take() { return std::exchange(pending_, {}); }
    void clear() { pending_ = {}; }

private:
    Navigation pending_;
};

}  // namespace cad
