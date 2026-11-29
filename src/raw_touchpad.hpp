#pragma once

#include "contact_frame.hpp"

#include <windows.h>
#include <hidsdi.h>

#include <map>
#include <string>
#include <vector>

namespace cad {

struct RawStats {
    std::uint64_t packets{};
    std::uint64_t decoded_frames{};
    std::uint64_t rejected_packets{};
    std::uint64_t total_microseconds{};
    std::uint64_t peak_microseconds{};
};

class RawTouchpad {
public:
    using Receiver = void (*)(void*, HANDLE, const Frame&);
    bool start(HWND window);
    void device_change(WPARAM change, HANDLE handle);
    void receive(HRAWINPUT input, void* context, Receiver receiver);
    std::wstring describe() const;
    const RawStats& stats() const { return stats_; }
    void reset_stats();
    void discard_partial_frames();

private:
    struct Slot {
        USHORT link{};
        UCHAR report_id{};
        HIDP_VALUE_CAPS x{};
        HIDP_VALUE_CAPS y{};
        double aspect{1.0};
        bool confidence{};
    };
    struct Device {
        std::wstring name;
        std::vector<std::byte> descriptor;
        std::vector<Slot> slots;
        USHORT count_link{};
        USHORT scan_link{};
        bool has_count{};
        bool has_scan_time{};
        FrameAssembler assembler;
    };
    Device& discover(HANDLE handle);
    std::map<HANDLE, Device> devices_;
    std::vector<std::byte> buffer_;
    RawStats stats_;
};

}  // namespace cad
