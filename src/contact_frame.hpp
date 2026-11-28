#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace cad {

struct Contact {
    std::uint32_t id{};
    double x{};
    double y{};
    bool down{};
    bool confident{};
};

struct Frame {
    std::array<Contact, 32> contacts{};
    std::size_t count{};
    std::uint64_t microseconds{};
    std::optional<std::uint32_t> scan_time;
    bool shift{};
};

// Hybrid HID reports specify the frame's contact count in the first packet.
// Continuation packets have a zero count and retain the frame's scan time.
class FrameAssembler {
public:
    std::optional<Frame> accept(std::size_t total, std::optional<std::uint32_t> scan,
                                std::span<const Contact> slots, std::uint64_t timestamp,
                                bool shift) {
        if (total > frame_.contacts.size()) {
            reset();
            return std::nullopt;
        }
        if (total != 0) {
            frame_ = {};
            frame_.microseconds = timestamp;
            frame_.scan_time = scan;
            frame_.shift = shift;
            expected_ = total;
        } else if (expected_ == 0 || scan != frame_.scan_time ||
                   timestamp < frame_.microseconds || timestamp - frame_.microseconds > 50'000) {
            reset();
            Frame empty{};
            empty.microseconds = timestamp;
            empty.scan_time = scan;
            empty.shift = shift;
            return empty;
        }

        for (const auto& slot : slots) {
            for (std::size_t i = 0; i < frame_.count; ++i) {
                if (frame_.contacts[i].id == slot.id) {
                    reset();
                    return std::nullopt;
                }
            }
            frame_.contacts[frame_.count++] = slot;
            if (frame_.count == expected_) {
                expected_ = 0;
                return frame_;
            }
        }
        return std::nullopt;
    }

    void reset() { expected_ = 0; }

private:
    Frame frame_;
    std::size_t expected_{};
};

}  // namespace cad
