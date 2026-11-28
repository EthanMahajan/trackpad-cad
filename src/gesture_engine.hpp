#pragma once

#include "contact_frame.hpp"

namespace cad {

struct Vector {
    double x{};
    double y{};
};

enum class Drag { none, pan, orbit };
enum class Arbitration { simultaneous, dominant, adaptive };
enum class Curve { linear, accelerated, power, natural, capped_power, smoothstep, motivity };

struct SpeedCurve {
    Curve style{Curve::linear};
    double midpoint{1.0};
    double growth{1.0};
    double limit{1.5};
};

double speed_multiplier(const SpeedCurve& curve, double speed);

struct Inertia {
    bool enabled{};
    double strength{0.6};
    double deceleration{10.0};   // Exponential decay rate per second.
    double maximum{3.0};        // Semantic units per second.
    double minimum{0.025};
};

struct Response {
    double sensitivity{1.0};
    Curve curve{Curve::linear};
    double acceleration{0.35};
    double exponent{1.2};
    bool reversed{};
    Inertia inertia{};
    SpeedCurve speed_curve{};
};

struct GestureSettings {
    Response pan;
    Response orbit;
    Response zoom;
    Arbitration arbitration{Arbitration::adaptive};
    double pan_threshold{0.002};
    double pinch_threshold{0.035};  // Absolute change in log separation.
    double hysteresis{1.6};         // Ratio required for adaptive mode to switch.
    double smoothing_hz{14.0};     // Zero bypasses the filter.
    double smoothing_speed{7.0};
    double velocity_window{0.045}; // Time constant for release velocity.
    bool exclusive_orbit{};        // Ignore separation while the orbit modifier is held.
    bool reject_pan_spikes{};
};

struct Navigation {
    Drag drag{};
    Vector translation{};
    double log_zoom{};
    bool inertial{};
};

class GestureEngine {
public:
    explicit GestureEngine(GestureSettings settings = {});
    Navigation update(const Frame& frame);
    Navigation advance(std::uint64_t microseconds);
    void cancel();
    void set_speed_curves(SpeedCurve pan, SpeedCurve zoom);

private:
    enum class Intent { undecided, translate, pinch };
    struct Pair {
        std::uint32_t first{};
        std::uint32_t second{};
        Vector center{};
        double distance{};
    };

    const Response& response(Drag drag) const;
    void rebase(const Pair& pair, const Frame& frame);
    void release(std::uint64_t microseconds);
    GestureSettings settings_;
    std::optional<Pair> previous_;
    std::uint64_t previous_time_{};
    std::optional<std::uint32_t> previous_scan_time_;
    Drag drag_{};
    Intent intent_{};
    Vector initial_center_{};
    double initial_distance_{};
    bool pan_started_{};
    bool pinch_started_{};
    Vector filtered_pan_{};
    double filtered_zoom_{};
    Vector pan_velocity_{};
    double zoom_velocity_{};
    Vector coast_pan_{};
    double coast_zoom_{};
    std::uint64_t coast_time_{};
};

}  // namespace cad
