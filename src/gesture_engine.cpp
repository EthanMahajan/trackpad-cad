#include "gesture_engine.hpp"

#include <algorithm>
#include <cmath>

namespace cad {
namespace {

constexpr double minimum_separation = 0.015;
constexpr std::uint64_t maximum_gap = 80'000;

Vector operator+(Vector a, Vector b) { return {a.x + b.x, a.y + b.y}; }
Vector operator-(Vector a, Vector b) { return {a.x - b.x, a.y - b.y}; }
Vector operator*(Vector a, double s) { return {a.x * s, a.y * s}; }
double length(Vector a) { return std::hypot(a.x, a.y); }

double gain(const Response& response, double speed) {
    double scale = response.sensitivity * (response.reversed ? -1.0 : 1.0);
    if (response.curve == Curve::accelerated) {
        scale *= 1.0 + response.acceleration * std::clamp(speed, 0.025, 8.0);
    } else if (response.curve == Curve::power) {
        scale *= std::pow(std::clamp(speed, 0.025, 8.0), response.exponent - 1.0);
    }
    return scale * speed_multiplier(response.speed_curve, speed);
}

double retained(double speed, const Inertia& settings) {
    if (!settings.enabled) {
        return 0;
    }
    speed = std::min(speed * settings.strength, settings.maximum);
    return speed >= settings.minimum ? speed : 0;
}

// Integrate a decaying velocity until it crosses the stopping speed.
double travel(double dt, double& speed, const Inertia& settings) {
    if (speed <= 0) {
        return 0;
    }
    const double decay = std::max(settings.deceleration, 0.001);
    const double duration = std::min(dt, std::log(speed / std::max(settings.minimum, 1e-9)) / decay);
    const double distance = speed * -std::expm1(-decay * duration) / decay;
    speed = duration < dt ? 0 : speed * std::exp(-decay * duration);
    return distance;
}
}  // namespace

double speed_multiplier(const SpeedCurve& curve, double speed) {
    if (curve.style == Curve::linear || curve.limit <= 1.0) {
        return 1.0;
    }
    const double minimum = 1.0 / curve.limit;
    if (speed <= 0) {
        return minimum;
    }
    const double ratio = speed / curve.midpoint;
    if (curve.style == Curve::capped_power) {
        return std::clamp(std::pow(ratio, curve.growth), minimum, curve.limit);
    }
    if (curve.style == Curve::natural) {
        const double ramp = -std::expm1(-std::log1p(minimum) * std::pow(ratio, curve.growth));
        return minimum + (curve.limit - minimum) * ramp;
    }
    const double log_limit = std::log(curve.limit);
    const double normalized = curve.growth * std::log(ratio) / log_limit;
    if (curve.style == Curve::smoothstep) {
        const double t = std::clamp(0.5 + normalized / 3.0, 0.0, 1.0);
        return std::exp(log_limit * (2.0 * t * t * (3.0 - 2.0 * t) - 1.0));
    }
    // Logarithmically symmetric sensitivity with Raw Accel's default tanh smoothing.
    return std::exp(log_limit * std::tanh(normalized));
}

GestureEngine::GestureEngine(GestureSettings settings) : settings_(settings) {}

void GestureEngine::set_speed_curves(SpeedCurve pan, SpeedCurve zoom) {
    settings_.pan.speed_curve = pan;
    settings_.zoom.speed_curve = zoom;
    cancel();
}

const Response& GestureEngine::response(Drag drag) const {
    return drag == Drag::orbit ? settings_.orbit : settings_.pan;
}

void GestureEngine::cancel() {
    previous_.reset();
    previous_scan_time_.reset();
    drag_ = Drag::none;
    intent_ = Intent::undecided;
    pan_started_ = false;
    pinch_started_ = false;
    filtered_pan_ = {};
    filtered_zoom_ = 0;
    pan_velocity_ = {};
    zoom_velocity_ = 0;
    coast_pan_ = {};
    coast_zoom_ = 0;
}

void GestureEngine::rebase(const Pair& pair, const Frame& frame) {
    previous_ = pair;
    previous_time_ = frame.microseconds;
    previous_scan_time_ = frame.scan_time;
    initial_center_ = pair.center;
    initial_distance_ = pair.distance;
    drag_ = frame.shift ? Drag::orbit : Drag::pan;
    intent_ = Intent::undecided;
    pan_started_ = false;
    pinch_started_ = false;
    filtered_pan_ = {};
    filtered_zoom_ = 0;
    pan_velocity_ = {};
    zoom_velocity_ = 0;
}

void GestureEngine::release(std::uint64_t microseconds) {
    const double age = (microseconds - previous_time_) * 1e-6;
    const double weight = std::exp(-age / std::max(settings_.velocity_window, 0.001));
    const double pan_speed = length(pan_velocity_);
    coast_pan_ = pan_speed > 0
        ? pan_velocity_ * (retained(pan_speed * weight, response(drag_).inertia) / pan_speed)
        : Vector{};
    coast_zoom_ = std::copysign(retained(std::abs(zoom_velocity_) * weight, settings_.zoom.inertia),
                               zoom_velocity_);
    coast_time_ = microseconds;
    previous_.reset();
}

Navigation GestureEngine::update(const Frame& frame) {
    std::array<const Contact*, 2> contacts{};
    std::size_t count{};
    std::size_t down{};
    for (std::size_t i = 0; i < std::min(frame.count, frame.contacts.size()); ++i) {
        const auto& contact = frame.contacts[i];
        if (contact.down) {
            ++down;
            if (contact.confident && std::isfinite(contact.x) && std::isfinite(contact.y) &&
                count < contacts.size()) {
                contacts[count++] = &contact;
            }
        }
    }
    if (down != 2 || count != 2 || contacts[0]->id == contacts[1]->id) {
        if (down == 0) {
            if (previous_ && frame.microseconds >= previous_time_ &&
                frame.microseconds - previous_time_ <= maximum_gap) {
                release(frame.microseconds);
            } else if (previous_) {
                cancel();
            }
        } else {
            cancel();
        }
        return {};
    }

    coast_pan_ = {};
    coast_zoom_ = 0;
    const auto& a = *contacts[0];
    const auto& b = *contacts[1];
    const Pair pair{std::min(a.id, b.id), std::max(a.id, b.id),
                    {(a.x + b.x) / 2, (a.y + b.y) / 2},
                    std::max(std::hypot(a.x - b.x, a.y - b.y), minimum_separation)};
    const Drag drag = frame.shift ? Drag::orbit : Drag::pan;
    if (!previous_ || pair.first != previous_->first || pair.second != previous_->second ||
        drag != drag_ || frame.microseconds < previous_time_ ||
        frame.microseconds - previous_time_ > maximum_gap) {
        rebase(pair, frame);
        return {};
    }

    double dt = (frame.microseconds - previous_time_) * 1e-6;
    if (frame.scan_time && previous_scan_time_) {
        const auto ticks = static_cast<std::uint16_t>(*frame.scan_time - *previous_scan_time_);
        // Precision Touchpad scan time is in 100-microsecond units. Reports
        // processed in the same Windows dispatch still have distinct scans.
        if (ticks > 0 && ticks <= maximum_gap / 100) {
            dt = ticks * 0.0001;
        }
    }
    if (dt <= 0 || !std::isfinite(dt)) {
        rebase(pair, frame);
        return {};
    }
    const bool allow_pinch = drag != Drag::orbit || !settings_.exclusive_orbit;
    Vector movement = pair.center - previous_->center;
    const double separation_travel = std::abs(pair.distance - previous_->distance) / 2;
    double zoom = allow_pinch ? std::log(pair.distance / previous_->distance) : 0;
    previous_ = pair;
    previous_time_ = frame.microseconds;
    previous_scan_time_ = frame.scan_time;

    // Discontinuities are rebased before they can affect output or release velocity.
    const double pan_limit = settings_.reject_pan_spikes && drag == Drag::pan
        ? std::min(.075, .025 + 3 * dt)
        : .16;
    if (!std::isfinite(movement.x) || !std::isfinite(movement.y) || !std::isfinite(zoom) ||
        length(movement) > pan_limit || std::abs(zoom) > 0.5) {
        rebase(pair, frame);
        return {};
    }

    pan_started_ |= length(pair.center - initial_center_) >= settings_.pan_threshold;
    pinch_started_ |= allow_pinch &&
        std::abs(std::log(pair.distance / initial_distance_)) >= settings_.pinch_threshold;
    const double pan_score = pan_started_ ? length(movement) : 0;
    // Compare the distance a finger traveled when spreading with the distance
    // both fingers translated. Log zoom is for scaling the camera, not classification.
    const double zoom_score = pinch_started_ ? separation_travel : 0;
    const auto before = intent_;
    if (settings_.arbitration != Arbitration::simultaneous) {
        if (intent_ == Intent::undecided && (pan_score > 0 || zoom_score > 0)) {
            intent_ = pan_score >= zoom_score ? Intent::translate : Intent::pinch;
        } else if (settings_.arbitration == Arbitration::adaptive) {
            const double margin = std::max(settings_.hysteresis, 1.0);
            if (intent_ == Intent::translate && zoom_score > std::max(pan_score * margin, 0.0004)) {
                intent_ = Intent::pinch;
            } else if (intent_ == Intent::pinch && pan_score > std::max(zoom_score * margin, 0.0004)) {
                intent_ = Intent::translate;
            }
        }
    }
    if (!pan_started_ || intent_ == Intent::pinch) {
        movement = {};
        filtered_pan_ = {};
        pan_velocity_ = {};
    }
    if (!pinch_started_ || intent_ == Intent::translate) {
        zoom = 0;
        filtered_zoom_ = 0;
        zoom_velocity_ = 0;
    }
    if (before != Intent::undecided && before != intent_) {
        // Suppress the classification frame, without shifting the next frame's origin.
        return {};
    }

    const double pan_speed = length(movement) / dt;
    const double zoom_speed = std::abs(zoom) / dt;
    movement = movement * gain(response(drag_), pan_speed);
    zoom *= gain(settings_.zoom, zoom_speed);
    const auto alpha = [&](double speed) {
        if (settings_.smoothing_hz <= 0) {
            return 1.0;
        }
        const double cutoff = settings_.smoothing_hz + settings_.smoothing_speed * speed;
        return -std::expm1(-6.283185307179586 * std::max(cutoff, 0.001) * dt);
    };
    filtered_pan_ = filtered_pan_ + (movement * (1.0 / dt) - filtered_pan_) * alpha(pan_speed);
    filtered_zoom_ += (zoom / dt - filtered_zoom_) * alpha(zoom_speed * 0.25);
    const double velocity_alpha = -std::expm1(-dt / std::max(settings_.velocity_window, 0.001));
    pan_velocity_ = pan_velocity_ + (filtered_pan_ - pan_velocity_) * velocity_alpha;
    zoom_velocity_ += (filtered_zoom_ - zoom_velocity_) * velocity_alpha;
    return {drag_, filtered_pan_ * dt, filtered_zoom_ * dt, false};
}

Navigation GestureEngine::advance(std::uint64_t microseconds) {
    if (previous_ || microseconds <= coast_time_ || (length(coast_pan_) == 0 && coast_zoom_ == 0)) {
        return {};
    }
    const double dt = (microseconds - coast_time_) * 1e-6;
    coast_time_ = microseconds;
    if (dt > 0.12) {
        cancel();
        return {};
    }
    double speed = length(coast_pan_);
    const double old_speed = speed;
    const double distance = travel(dt, speed, response(drag_).inertia);
    const Vector movement = old_speed > 0 ? coast_pan_ * (distance / old_speed) : Vector{};
    if (old_speed > 0) {
        coast_pan_ = coast_pan_ * (speed / old_speed);
    }
    double zoom_speed = std::abs(coast_zoom_);
    const double zoom = std::copysign(travel(dt, zoom_speed, settings_.zoom.inertia), coast_zoom_);
    coast_zoom_ = std::copysign(zoom_speed, coast_zoom_);
    return {drag_, movement, zoom, true};
}

}  // namespace cad
