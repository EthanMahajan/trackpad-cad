#pragma once

#include "gesture_engine.hpp"

namespace cad {

enum class Support { unavailable, emulated, native };

struct Capabilities {
    Support pan{};
    Support orbit{};
    Support zoom{};
    Support automatic_pivot{};
    Support custom_pivot{};
    Support simultaneous{};
};

class NavigationBackend {
public:
    virtual ~NavigationBackend() = default;
    virtual Capabilities capabilities() const = 0;
    virtual void apply(const Navigation& motion) = 0;
    virtual void finish() = 0;
    virtual void cancel() = 0;
};

}  // namespace cad
