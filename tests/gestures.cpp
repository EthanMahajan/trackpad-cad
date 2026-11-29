#include "camera_motion.hpp"
#include "gesture_engine.hpp"
#include "input_sequence.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>

namespace {
void check(bool value, const char* reason) {
    if (!value) {
        std::cerr << reason << '\n';
        std::exit(1);
    }
}

bool near(double a, double b) { return std::abs(a - b) < 1e-10; }

cad::Frame frame(std::uint64_t time, double x, double y, double span = .2, bool shift = false) {
    cad::Frame f;
    f.contacts[0] = {3, x - span / 2, y, true, true};
    f.contacts[1] = {8, x + span / 2, y, true, true};
    f.count = 2;
    f.shift = shift;
    f.microseconds = time;
    return f;
}

bool quiet(cad::Navigation output) {
    return near(output.translation.x, 0) && near(output.translation.y, 0) && near(output.log_zoom, 0);
}

cad::GestureSettings settings() {
    cad::GestureSettings options;
    options.smoothing_hz = 0;
    options.pan_threshold = 0;
    return options;
}
}  // namespace

int main() {
    cad::InputSequence sequence;
    sequence.raw_owned = true;
    sequence.raw_contacts = 2;
    cad::GestureEngine after_stall(settings());
    after_stall.update(frame(0, .2, .3));
    check(sequence.rebase_raw(), "A stale raw backlog discards the active baseline");
    after_stall.cancel();
    check(sequence.can_claim_raw(2, true, true) && !sequence.can_claim_raw(2, true, false),
          "A held SOLIDWORKS gesture can reacquire only while the pointer stream is owned");
    check(quiet(after_stall.update(frame(65'000, .7, .3))) &&
          near(after_stall.update(frame(72'000, .71, .3)).translation.x, .01),
          "The first fresh frame rebases and the next moves without replaying backlog");
    sequence.cancel();
    check(!sequence.rebase_raw() && !sequence.can_claim_raw(2, true, true),
          "Stale reports cannot undo an explicit focus or mouse cancellation");
    constexpr auto wrap = std::uint64_t{1} << 32;
    const auto pointer_sample = [&](std::uint32_t tick) {
        return cad::pointer_sample_from_ticks(tick, wrap + 40, wrap - 20, 100'000, 160'000);
    };
    check(pointer_sample(3) - pointer_sample(0xfffffffe) == 5000,
          "Batched pointer messages preserve sample spacing across rollover");
    check(160'000 - pointer_sample(0xfffffff0) > cad::stale_input_us &&
          160'000 - pointer_sample(4) < cad::stale_input_us,
          "Dispatching old and new pointer samples together preserves their ages");
    cad::BatchLatency latency;
    for (unsigned i = 1; i <= 100; ++i) latency.record(i);
    check(latency.peak() == 100 && latency.p95() == 95, "Batch-to-redraw percentile includes the oldest delta");
    for (unsigned i = 0; i < 128; ++i) latency.record(5);
    check(latency.peak() == 100 && latency.p95() == 5, "Percentile rolls while peak survives");
    for (const auto style : {cad::Curve::natural, cad::Curve::capped_power, cad::Curve::smoothstep, cad::Curve::motivity}) {
        const cad::SpeedCurve curve{style, 0.75, 1.1, 2.0};
        check(near(cad::speed_multiplier(curve, 0), 0.5), "Nonlinear slow-speed limit");
        check(near(cad::speed_multiplier(curve, 0.75), 1), "Nonlinear neutral midpoint");
        check(cad::speed_multiplier(curve, 0.25) < 1 && cad::speed_multiplier(curve, 2.25) > 1,
              "Slow gestures gain precision and fast gestures gain speed");
        check(near(cad::speed_multiplier(curve, 1e20), 2), "Nonlinear fast-speed limit");
    }
    const cad::SpeedCurve motivity{cad::Curve::motivity, 0.75, 1.1, 2.0};
    check(near(cad::speed_multiplier(motivity, 0.25) * cad::speed_multiplier(motivity, 2.25), 1),
          "Motivity is logarithmically symmetric around the midpoint");
    check(near(cad::speed_multiplier({}, 5), 1), "Linear response leaves speed unchanged");
    const auto motion_for_interval = [&](std::uint64_t interval) {
        auto options = settings();
        options.arbitration = cad::Arbitration::simultaneous;
        cad::GestureEngine accelerated(options);
        accelerated.set_speed_curves(motivity, motivity);
        accelerated.update(frame(0, .4, .3));
        return accelerated.update(frame(interval, .424, .318, .21));
    };
    const auto slow_response = motion_for_interval(75'000);
    const auto fast_response = motion_for_interval(12'000);
    check(slow_response.translation.x < .024 && fast_response.translation.x > .024 &&
          near(slow_response.translation.x / slow_response.translation.y,
               fast_response.translation.x / fast_response.translation.y),
          "Motivity scales diagonal pan without changing direction");
    const auto linear_zoom = std::log(.21 / .20);
    check(slow_response.log_zoom < linear_zoom && fast_response.log_zoom > linear_zoom,
          "Motivity scales incremental pinch by speed");
    cad::GestureEngine engine(settings());
    check(quiet(engine.update(frame(0, .4, .3))), "Baseline");
    auto out = engine.update(frame(8'000, .42, .3));
    check(out.drag == cad::Drag::pan && near(out.translation.x, .02) && near(out.translation.y, 0), "Horizontal");
    out = engine.update(frame(16'000, .42, .33));
    check(near(out.translation.x, 0) && near(out.translation.y, .03), "Vertical");
    out = engine.update(frame(24'000, .445, .36));
    check(near(out.translation.x, .025) && near(out.translation.y, .03), "Diagonal");
    auto reordered = frame(32'000, .465, .34);
    std::swap(reordered.contacts[0], reordered.contacts[1]);
    out = engine.update(reordered);
    check(near(out.translation.x, .02) && near(out.translation.y, -.02), "Stable identifiers despite order");
    check(quiet(engine.update(frame(40'000, .48, .33, .2, true))), "Shift rebases");
    out = engine.update(frame(48'000, .49, .35, .2, true));
    check(out.drag == cad::Drag::orbit && near(out.translation.x, .01) && near(out.translation.y, .02), "Orbit");
    check(quiet(engine.update(frame(56'000, .5, .36))), "Shift release rebases");
    auto replacement = frame(64'000, .7, .6);
    replacement.contacts[1].id = 9;
    check(quiet(engine.update(replacement)), "Finger replacement");
    replacement.contacts[2] = {10, .3, .4, true, true};
    replacement.count = 3;
    check(quiet(engine.update(replacement)), "Third finger");
    check(quiet(engine.update(frame(90'000, .4, .3))), "Rebase after third finger");
    check(quiet(engine.update(frame(200'000, .3, .2))), "Rebase after report gap");
    engine.cancel();
    check(quiet(engine.update(frame(208'000, .6, .5))), "External cancellation guards focus and device changes");

    auto simultaneous = settings();
    simultaneous.arbitration = cad::Arbitration::simultaneous;
    cad::GestureEngine pinch(simultaneous);
    pinch.update(frame(0, .5, .3));
    out = pinch.update(frame(8'000, .505, .315, .202));
    check(near(out.log_zoom, 0), "Suppress slight separation change");
    out = pinch.update(frame(16'000, .51, .33, .24));
    check(near(out.translation.x, .005) && near(out.log_zoom, std::log(.24 / .202)), "Parallel pan and pinch");
    out = pinch.update(frame(24'000, .51, .33, .22));
    check(near(out.log_zoom, std::log(.22 / .24)), "Pinch contraction");

    simultaneous.exclusive_orbit = true;
    cad::GestureEngine isolated(simultaneous);
    isolated.update(frame(0, .4, .3));
    isolated.update(frame(8'000, .42, .3, .24));
    check(quiet(isolated.update(frame(16'000, .42, .3, .24, true))), "Shift resets motion and pinch");
    out = isolated.update(frame(24'000, .44, .33, .29, true));
    check(out.drag == cad::Drag::orbit && near(out.translation.x, .02) && near(out.translation.y, .03) &&
          near(out.log_zoom, 0), "Finger spacing changes cannot zoom during orbit");
    check(quiet(isolated.update(frame(32'000, .44, .33, .29))), "Releasing Shift starts a new baseline");
    check(isolated.update(frame(40'000, .44, .33, .25)).log_zoom < 0, "Pinch resumes after orbit");

    cad::CameraMotion delivery;
    delivery.add({cad::Drag::pan, {.03, .04}, .2});
    delivery.add({cad::Drag::orbit, {.01, .02}, .1});
    delivery.add({cad::Drag::orbit, {.02, -.01}, 0});
    out = delivery.take();
    check(out.drag == cad::Drag::orbit && near(out.translation.x, .03) && near(out.translation.y, .01) &&
          near(out.log_zoom, 0) && delivery.empty(), "Delayed delivery across a mode change contains only orbit");
    delivery.add({cad::Drag::orbit, {.01, .02}, 0});
    delivery.add({cad::Drag::pan, {.03, .04}, -.1});
    out = delivery.take();
    check(out.drag == cad::Drag::pan && near(out.translation.x, .03) && near(out.translation.y, .04) &&
          near(out.log_zoom, -.1), "Delayed delivery after Shift release contains only the new mode");
    delivery.add({cad::Drag::pan, {.03, .04}, 0});
    delivery.clear();
    check(delivery.empty(), "Shift can discard pending motion before the next frame");
    delivery.add({cad::Drag::pan, {.03, .04}, 0}, 1'000);
    delivery.add({cad::Drag::pan, {.02, .03}, 0}, 20'000);
    check(!delivery.expired(46'000) && delivery.expired(46'001),
          "Motion expiration uses the oldest pending sample");
    check(cad::camera_interval(0) == 16'668 && cad::camera_interval(12'000) == 24'000 &&
          cad::camera_interval(100'000) == 40'000,
          "Redraw pacing leaves input time between refreshes and has a bounded interval");
    check(cad::camera_deadline(105'000, 5'000, 5'000) == 116'668 &&
          cad::camera_deadline(112'000, 12'000, 12'000) == 124'000 &&
          cad::camera_deadline(155'000, 55'000, 15'000) == 159'000,
          "Fast frames keep their cadence and a render stall cannot trigger an immediate second refresh");
    auto redraw_cost = cad::update_camera_cost(cad::initial_camera_cost, 120'000);
    check(cad::camera_interval(redraw_cost) <= 23'000,
          "A slow first refresh cannot push subsequent redraws to the slowest cadence");
    redraw_cost = cad::update_camera_cost(cad::update_camera_cost(redraw_cost, 4'000), 4'000);
    check(cad::camera_interval(redraw_cost) == 16'668,
          "The normal cadence returns after two warm redraws");
    for (int n = 0; n < 12; ++n) {
        redraw_cost = cad::update_camera_cost(redraw_cost, 26'000);
    }
    check(cad::camera_interval(redraw_cost) >= 39'000,
          "Sustained heavy redraws still get time to process input");

    auto filtered = settings();
    filtered.reject_pan_spikes = true;
    cad::GestureEngine fragile(filtered);
    auto hardware_frame = frame(100'000, .40, .30);
    hardware_frame.scan_time = 65'500;
    fragile.update(hardware_frame);
    hardware_frame = frame(100'000, .41, .31);
    hardware_frame.scan_time = 34;
    out = fragile.update(hardware_frame);
    check(near(out.translation.x, .01) && near(out.translation.y, .01),
          "Wrapped hardware timestamps distinguish reports arriving together");
    hardware_frame = frame(101'000, .52, .31);
    hardware_frame.scan_time = 104;
    check(quiet(fragile.update(hardware_frame)), "A pan spike is rebased without moving the camera");
    hardware_frame = frame(107'000, .53, .31);
    hardware_frame.scan_time = 174;
    check(near(fragile.update(hardware_frame).translation.x, .01), "Normal pan resumes after a spike");

    auto dominant = settings();
    dominant.arbitration = cad::Arbitration::dominant;
    cad::GestureEngine locked(dominant);
    locked.update(frame(0, .4, .3));
    locked.update(frame(8'000, .44, .3));
    check(quiet(locked.update(frame(16'000, .44, .3, .25))), "Dominant mode retains original intent");
    cad::GestureEngine adaptive(settings());
    adaptive.update(frame(0, .4, .3));
    adaptive.update(frame(8'000, .44, .3));
    check(quiet(adaptive.update(frame(16'000, .44, .3, .25))), "Adaptive transition rebases");
    check(adaptive.update(frame(24'000, .44, .3, .28)).log_zoom > 0, "Adaptive pinch takes over");
    check(quiet(adaptive.update(frame(32'000, .47, .33, .28))), "Adaptive pan transition rebases");
    check(adaptive.update(frame(40'000, .5, .36, .28)).translation.x > 0, "Adaptive pan resumes");
    cad::GestureEngine diagonal(settings());
    diagonal.update(frame(0, .4, .3, .14));
    diagonal.update(frame(8'000, .41, .31, .14));
    out = diagonal.update(frame(16'000, .42, .32, .15));
    check(near(out.translation.x, .01) && near(out.translation.y, .01) && near(out.log_zoom, 0),
          "A small spread during a diagonal drag stays in pan, even with close fingers");

    auto accelerated = settings();
    accelerated.pan.curve = cad::Curve::accelerated;
    cad::GestureEngine motion(accelerated);
    motion.update(frame(0, .4, .3));
    const auto slow = motion.update(frame(8'000, .4003, .3));
    const auto fast = motion.update(frame(16'000, .43, .3));
    check(fast.translation.x / .0297 > slow.translation.x / .0003, "Velocity gain increases at speed");
    cad::GestureEngine circle(settings());
    circle.update(frame(0, .6, .3));
    double x{}, y{};
    for (int i = 1; i <= 60; ++i) {
        const double angle = i * 6.283185307179586 / 60;
        out = circle.update(frame(i * 8'000, .5 + .1 * std::cos(angle), .3 + .1 * std::sin(angle)));
        x += out.translation.x;
        y += out.translation.y;
    }
    check(near(x, 0) && near(y, 0), "Curved motion closes without directional bias");

    auto inertial = settings();
    inertial.pan.inertia.enabled = true;
    const auto run = [&](cad::GestureEngine& test) {
        for (int i = 0; i < 10; ++i) {
            test.update(frame(i * 10'000, .4 + i * .01, .3 + i * .01));
        }
        cad::Frame release;
        release.microseconds = 100'000;
        test.update(release);
    };
    cad::GestureEngine coast(inertial), spaced(inertial), disabled(settings());
    run(coast);
    run(spaced);
    run(disabled);
    check(quiet(disabled.advance(110'000)), "Pan inertia can be independently disabled");
    const auto first = coast.advance(110'000);
    const auto second = coast.advance(120'000);
    const auto whole = spaced.advance(120'000);
    check(first.inertial && first.translation.x > second.translation.x && second.translation.x > 0,
          "Release velocity and exponential decay");
    check(near(whole.translation.x, first.translation.x + second.translation.x), "Frame-rate independent inertia");
    auto touch = frame(123'000, .4, .3);
    touch.count = 1;
    coast.update(touch);
    check(quiet(coast.advance(130'000)), "Any new contact immediately stops inertia");
    spaced.cancel();
    check(quiet(spaced.advance(130'000)), "External lifecycle cancellation stops inertia");
}
