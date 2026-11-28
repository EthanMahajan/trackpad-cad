#include "gesture_engine.hpp"

#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using FrameEntry = std::pair<std::uint64_t, cad::Frame>;

template <class T>
T number(std::string_view field) {
    T result{};
    const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), result);
    if (error != std::errc{} || end != field.data() + field.size()) {
        throw std::runtime_error("invalid numeric field");
    }
    return result;
}

bool flag(std::string_view field) {
    if (field != "0" && field != "1") {
        throw std::runtime_error("invalid flag");
    }
    return field == "1";
}

std::vector<FrameEntry> read_frames(const std::filesystem::path& path) {
    std::ifstream input(path);
    std::string line;
    if (!std::getline(input, line) ||
        line != "sequence,microseconds,source,device,scan_time,shift,id,x,y,down,confident") {
        throw std::runtime_error("invalid or missing probe CSV header");
    }
    std::vector<FrameEntry> frames;
    std::uint64_t sequence{};
    bool empty{};
    std::size_t row{1};
    while (std::getline(input, line)) {
        ++row;
        try {
            std::array<std::string_view, 11> fields{};
            std::string_view suffix(line);
            for (std::size_t i = 0; i < fields.size(); ++i) {
                const auto separator = suffix.find(',');
                const bool last = i + 1 == fields.size();
                if (last != (separator == std::string_view::npos)) {
                    throw std::runtime_error("expected 11 columns");
                }
                fields[i] = suffix.substr(0, separator);
                if (!last) {
                    suffix.remove_prefix(separator + 1);
                }
            }
            if (fields[2] != "raw") {
                throw std::runtime_error("unknown input source");
            }
            const auto id = number<std::uint64_t>(fields[0]);
            const auto time = number<std::uint64_t>(fields[1]);
            const auto device = number<std::uint64_t>(fields[3]);
            const auto scan = fields[4].empty() ? std::nullopt
                : std::optional{number<std::uint32_t>(fields[4])};
            const bool shift = flag(fields[5]);
            if (frames.empty() || id > sequence) {
                if (!frames.empty() && time < frames.back().second.microseconds) {
                    throw std::runtime_error("timestamps went backwards");
                }
                frames.push_back({device, {}});
                frames.back().second.microseconds = time;
                frames.back().second.scan_time = scan;
                frames.back().second.shift = shift;
                sequence = id;
                empty = false;
            }
            auto& [current_device, frame] = frames.back();
            if (id != sequence || time != frame.microseconds || scan != frame.scan_time ||
                device != current_device || shift != frame.shift || empty) {
                throw std::runtime_error("inconsistent frame metadata");
            }
            if (fields[6].empty()) {
                if (frame.count != 0 || !fields[7].empty() || !fields[8].empty() ||
                    !fields[9].empty() || !fields[10].empty()) {
                    throw std::runtime_error("invalid empty frame");
                }
                empty = true;
                continue;
            }
            if (frame.count == frame.contacts.size()) {
                throw std::runtime_error("contact count exceeded");
            }
            const double x = number<double>(fields[7]);
            const double y = number<double>(fields[8]);
            if (!std::isfinite(x) || !std::isfinite(y)) {
                throw std::runtime_error("non-finite coordinate");
            }
            frame.contacts[frame.count++] = {number<std::uint32_t>(fields[6]), x, y,
                                             flag(fields[9]), flag(fields[10])};
        } catch (const std::exception& error) {
            throw std::runtime_error("line " + std::to_string(row) + ": " + error.what());
        }
    }
    if (input.bad() || frames.empty()) {
        throw std::runtime_error("missing or unreadable contact frames");
    }
    return frames;
}

std::vector<FrameEntry> synthetic_frames() {
    std::vector<FrameEntry> frames;
    frames.reserve(20'000);
    for (std::uint64_t i = 0; i < 20'000; ++i) {
        cad::Frame frame;
        const auto phase = i % 100;
        frame.microseconds = i * 7'000;
        frame.shift = phase >= 50;
        if (phase < 90) {
            const double t = phase / 10.0;
            const double x = .4 + .08 * std::sin(t);
            const double y = .3 + .09 * std::cos(t);
            const double radius = .11 + .04 * std::sin(phase / 20.0);
            frame.contacts[0] = {2, x - radius, y, true, true};
            frame.contacts[1] = {9, x + radius, y, true, true};
            frame.count = 2;
        }
        frames.push_back({1, frame});
    }
    return frames;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: gesture-replay <probe.csv|--synthetic> [--linear|--accelerated|--power]\n"
                     "       [--unfiltered] [--simultaneous|--dominant|--adaptive] [--inertia] [--commands]\n";
        return 2;
    }
    try {
        cad::GestureSettings settings;
        bool commands = false;
        for (int i = 2; i < argc; ++i) {
            const std::string_view option = argv[i];
            if (option == "--unfiltered") {
                settings.smoothing_hz = 0;
            } else if (option == "--inertia") {
                settings.pan.inertia.enabled = settings.orbit.inertia.enabled = settings.zoom.inertia.enabled = true;
            } else if (option == "--commands") {
                commands = true;
            } else if (option == "--simultaneous") {
                settings.arbitration = cad::Arbitration::simultaneous;
            } else if (option == "--dominant") {
                settings.arbitration = cad::Arbitration::dominant;
            } else if (option == "--adaptive") {
                settings.arbitration = cad::Arbitration::adaptive;
            } else if (option == "--linear" || option == "--accelerated" || option == "--power") {
                const auto curve = option == "--linear" ? cad::Curve::linear :
                    option == "--accelerated" ? cad::Curve::accelerated : cad::Curve::power;
                settings.pan.curve = settings.orbit.curve = settings.zoom.curve = curve;
            } else {
                throw std::runtime_error("unknown option " + std::string(option));
            }
        }
        const auto frames = std::string_view(argv[1]) == "--synthetic"
            ? synthetic_frames() : read_frames(std::filesystem::path(argv[1]));
        cad::GestureEngine engine(settings);
        std::vector<std::pair<std::uint64_t, cad::Navigation>> output;
        if (commands) {
            output.reserve(frames.size() * 2);
        }
        double pan{}, orbit{}, zoom{};
        std::size_t moves{};
        const auto consume = [&](std::uint64_t time, const cad::Navigation& command) {
            if (command.translation.x == 0 && command.translation.y == 0 && command.log_zoom == 0) {
                return;
            }
            ++moves;
            const double distance = std::hypot(command.translation.x, command.translation.y);
            (command.drag == cad::Drag::orbit ? orbit : pan) += distance;
            zoom += std::abs(command.log_zoom);
            if (commands) {
                output.emplace_back(time, command);
            }
        };
        std::uint64_t current_device = frames.front().first;
        std::uint64_t tick = frames.front().second.microseconds;
        constexpr std::uint64_t interval = 8'333;
        const auto started = std::chrono::steady_clock::now();
        for (const auto& [device, frame] : frames) {
            if (device != current_device || (frame.microseconds >= tick && frame.microseconds - tick > 120'000)) {
                engine.cancel();
                current_device = device;
                tick = frame.microseconds;
            }
            while (frame.microseconds > tick) {
                consume(tick, engine.advance(tick));
                tick += interval;
            }
            consume(frame.microseconds, engine.update(frame));
        }
        for (int i = 0; i < 180; ++i, tick += interval) {
            consume(tick, engine.advance(tick));
        }
        const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started);
        std::cerr << frames.size() << " frames, " << moves << " commands, " << elapsed.count() / frames.size()
                  << " us/frame (classification, timer ticks and accumulation)\n"
                  << "Accumulated travel  pan=" << pan << " orbit=" << orbit << " log-zoom=" << zoom << '\n';
        if (commands) {
            std::cout << "microseconds,drag,dx,dy,log_zoom,inertial\n";
            for (const auto& [time, command] : output) {
                std::cout << time << ',' << static_cast<int>(command.drag) << ',' << command.translation.x << ','
                          << command.translation.y << ',' << command.log_zoom << ',' << command.inertial << '\n';
            }
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
