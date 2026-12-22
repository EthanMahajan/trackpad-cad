#include "raw_touchpad.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>

namespace cad {
namespace {

constexpr USHORT digitizer = 0x0d;
constexpr USHORT desktop = 0x01;
constexpr USHORT touchpad = 0x05;
constexpr USHORT finger = 0x22;
constexpr USHORT tip = 0x42;
constexpr USHORT confidence = 0x47;
constexpr USHORT contact_id = 0x51;
constexpr USHORT count = 0x54;
constexpr USHORT scan_time = 0x56;
constexpr USHORT axis_x = 0x30;
constexpr USHORT axis_y = 0x31;

using Clock = std::chrono::steady_clock;

std::uint64_t micros(Clock::duration elapsed) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
}

template<class Cap>
bool has_usage(const Cap& cap, USHORT page, USHORT usage) {
    return cap.UsagePage == page && (cap.IsRange
        ? usage >= cap.Range.UsageMin && usage <= cap.Range.UsageMax
        : usage == cap.NotRange.Usage);
}

std::optional<ULONG> usage(PHIDP_PREPARSED_DATA descriptor, USHORT page, USHORT link,
                           USHORT id, PCHAR report, ULONG length) {
    ULONG value{};
    if (HidP_GetUsageValue(HidP_Input, page, link, id, &value, descriptor, report, length)
        != HIDP_STATUS_SUCCESS) {
        return std::nullopt;
    }
    return value;
}

double logical_value(ULONG value, const HIDP_VALUE_CAPS& axis) {
    if (axis.LogicalMin < 0 && axis.BitSize > 0 && axis.BitSize <= 32) {
        const auto sign = std::uint64_t{1} << (axis.BitSize - 1);
        if ((value & sign) != 0) {
            return static_cast<double>(value) - static_cast<double>(sign * 2);
        }
    }
    return value;
}

double normalized(ULONG value, const HIDP_VALUE_CAPS& axis) {
    const double extent = static_cast<double>(axis.LogicalMax) - axis.LogicalMin;
    return std::clamp((logical_value(value, axis) - axis.LogicalMin) / extent, 0.0, 1.0);
}

double physical_extent(const HIDP_VALUE_CAPS& axis) {
    int exponent = axis.UnitsExp & 0xf;
    if (exponent >= 8) {
        exponent -= 16;
    }
    return (static_cast<double>(axis.PhysicalMax) - axis.PhysicalMin) * std::pow(10.0, exponent);
}
}  // namespace

bool RawTouchpad::start(HWND window) {
    RAWINPUTDEVICE registration{digitizer, touchpad, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, window};
    if (!RegisterRawInputDevices(&registration, 1, sizeof(registration))) {
        return false;
    }
    UINT size{};
    if (GetRawInputDeviceList(nullptr, &size, sizeof(RAWINPUTDEVICELIST)) == 0 && size > 0) {
        std::vector<RAWINPUTDEVICELIST> devices(size);
        const UINT found = GetRawInputDeviceList(devices.data(), &size, sizeof(devices[0]));
        if (found != UINT(-1)) {
            for (UINT i = 0; i < found; ++i) {
                device_change(GIDC_ARRIVAL, devices[i].hDevice);
            }
        }
    }
    return true;
}

void RawTouchpad::device_change(WPARAM change, HANDLE handle) {
    if (change == GIDC_REMOVAL) {
        devices_.erase(handle);
        return;
    }
    RID_DEVICE_INFO info{};
    info.cbSize = sizeof(info);
    UINT bytes = sizeof(info);
    if (GetRawInputDeviceInfoW(handle, RIDI_DEVICEINFO, &info, &bytes) != UINT(-1) &&
        info.dwType == RIM_TYPEHID && info.hid.usUsagePage == digitizer &&
        info.hid.usUsage == touchpad) {
        discover(handle);
    }
}

RawTouchpad::Device& RawTouchpad::discover(HANDLE handle) {
    auto [it, added] = devices_.try_emplace(handle);
    Device& device = it->second;
    if (!added) {
        return device;
    }
    UINT size{};
    GetRawInputDeviceInfoW(handle, RIDI_DEVICENAME, nullptr, &size);
    if (size != 0) {
        device.name.resize(size);
        if (GetRawInputDeviceInfoW(handle, RIDI_DEVICENAME, device.name.data(), &size) == UINT(-1)) {
            device.name.clear();
        }
        device.name.resize(device.name.find(L'\0') == std::wstring::npos
            ? device.name.size() : device.name.find(L'\0'));
        if (const auto first = device.name.find(L'#'); first != std::wstring::npos) {
            const auto last = device.name.find(L'#', first + 1);
            device.name = device.name.substr(first + 1,
                last == std::wstring::npos ? std::wstring::npos : last - first - 1);
        }
    }
    size = 0;
    GetRawInputDeviceInfoW(handle, RIDI_PREPARSEDDATA, nullptr, &size);
    if (size == 0) {
        return device;
    }
    device.descriptor.resize(size);
    if (GetRawInputDeviceInfoW(handle, RIDI_PREPARSEDDATA, device.descriptor.data(), &size) == UINT(-1)) {
        device.descriptor.clear();
        return device;
    }
    auto descriptor = reinterpret_cast<PHIDP_PREPARSED_DATA>(device.descriptor.data());
    HIDP_CAPS caps{};
    if (HidP_GetCaps(descriptor, &caps) != HIDP_STATUS_SUCCESS) {
        return device;
    }
    std::vector<HIDP_VALUE_CAPS> values(caps.NumberInputValueCaps);
    USHORT value_count = caps.NumberInputValueCaps;
    if (HidP_GetValueCaps(HidP_Input, values.data(), &value_count, descriptor) != HIDP_STATUS_SUCCESS) {
        return device;
    }
    values.resize(value_count);
    std::vector<HIDP_BUTTON_CAPS> buttons(caps.NumberInputButtonCaps);
    USHORT button_count = caps.NumberInputButtonCaps;
    if (HidP_GetButtonCaps(HidP_Input, buttons.data(), &button_count, descriptor) != HIDP_STATUS_SUCCESS) {
        return device;
    }
    buttons.resize(button_count);
    for (const auto& value : values) {
        if (has_usage(value, digitizer, count)) {
            device.has_count = true;
            device.count_link = value.LinkCollection;
        }
        if (has_usage(value, digitizer, scan_time)) {
            device.has_scan_time = true;
            device.scan_link = value.LinkCollection;
        }
        if (!has_usage(value, digitizer, contact_id) || value.LinkUsage != finger) {
            continue;
        }
        const auto axis = [&](USHORT id) {
            return std::find_if(values.begin(), values.end(), [&](const auto& candidate) {
                return candidate.LinkCollection == value.LinkCollection &&
                       candidate.ReportID == value.ReportID &&
                       has_usage(candidate, desktop, id) && candidate.LogicalMax > candidate.LogicalMin;
            });
        };
        const auto button = [&](USHORT id) {
            return std::any_of(buttons.begin(), buttons.end(), [&](const auto& candidate) {
                return candidate.LinkCollection == value.LinkCollection &&
                       candidate.ReportID == value.ReportID && has_usage(candidate, digitizer, id);
            });
        };
        const auto x = axis(axis_x);
        const auto y = axis(axis_y);
        if (x != values.end() && y != values.end() && button(tip)) {
            const double width = physical_extent(*x);
            const double height = physical_extent(*y);
            const double aspect = width > 0 && height > 0 && x->Units == y->Units ? height / width : 1.0;
            device.slots.push_back({value.LinkCollection, value.ReportID, *x, *y, aspect, button(confidence)});
        }
    }
    // Link indices reflect descriptor order. Value capabilities need not.
    std::sort(device.slots.begin(), device.slots.end(), [](const Slot& a, const Slot& b) {
        return a.link < b.link;
    });
    return device;
}

void RawTouchpad::receive(HRAWINPUT input, void* context, Receiver receiver) {
    const auto started = Clock::now();
    const auto read = [&] {
        auto capacity = static_cast<UINT>(buffer_.size());
        return GetRawInputData(input, RID_INPUT, buffer_.data(), &capacity, sizeof(RAWINPUTHEADER));
    };
    if (buffer_.empty()) {
        buffer_.resize(512);
    }
    auto size = read();
    if (size == UINT(-1)) {
        UINT required{};
        if (GetRawInputData(input, RID_INPUT, nullptr, &required, sizeof(RAWINPUTHEADER)) != 0 ||
            required <= buffer_.size()) {
            return;
        }
        buffer_.resize(required);
        size = read();
    }
    if (size == UINT(-1) || size < offsetof(RAWINPUT, data.hid.bRawData) || size > buffer_.size()) {
        return;
    }
    const auto* raw = reinterpret_cast<const RAWINPUT*>(buffer_.data());
    if (raw->header.dwType != RIM_TYPEHID) {
        return;
    }
    auto& device = discover(raw->header.hDevice);
    if (device.descriptor.empty() || device.slots.empty()) {
        // Retry discovery on the next packet if the descriptor was temporarily
        // unavailable during device arrival or resume from sleep.
        devices_.erase(raw->header.hDevice);
        ++stats_.rejected_packets;
        return;
    }
    const auto& hid = raw->data.hid;
    const auto available = size - offsetof(RAWINPUT, data.hid.bRawData);
    if (hid.dwSizeHid == 0 || hid.dwCount > available / hid.dwSizeHid) {
        return;
    }
    auto descriptor = reinterpret_cast<PHIDP_PREPARSED_DATA>(device.descriptor.data());
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    for (DWORD i = 0; i < hid.dwCount; ++i) {
        const auto packet_started = i == 0 ? started : Clock::now();
        ++stats_.packets;
        auto report = reinterpret_cast<PCHAR>(buffer_.data() + offsetof(RAWINPUT, data.hid.bRawData)
                                              + i * hid.dwSizeHid);
        const ULONG length = hid.dwSizeHid;
        const auto total = device.has_count
            ? usage(descriptor, digitizer, device.count_link, count, report, length) : std::nullopt;
        if (!total || device.slots.empty()) {
            ++stats_.rejected_packets;
            continue;
        }
        const auto scan = device.has_scan_time
            ? usage(descriptor, digitizer, device.scan_link, scan_time, report, length) : std::nullopt;
        std::array<Contact, 32> contacts{};
        std::size_t slots{};
        for (const Slot& slot : device.slots) {
            if (static_cast<UCHAR>(*report) != slot.report_id || slots == contacts.size()) {
                continue;
            }
            const auto id = usage(descriptor, digitizer, slot.link, contact_id, report, length);
            const auto x = usage(descriptor, desktop, slot.link, axis_x, report, length);
            const auto y = usage(descriptor, desktop, slot.link, axis_y, report, length);
            USAGE pressed[16]{};
            ULONG pressed_count = 16;
            if (!id || !x || !y ||
                HidP_GetUsages(HidP_Input, digitizer, slot.link, pressed, &pressed_count,
                               descriptor, report, length) != HIDP_STATUS_SUCCESS) {
                continue;
            }
            const auto has_button = [&](USHORT button) {
                return std::find(pressed, pressed + pressed_count, button) != pressed + pressed_count;
            };
            contacts[slots++] = {*id, normalized(*x, slot.x), normalized(*y, slot.y) * slot.aspect,
                                 has_button(tip), !slot.confidence || has_button(confidence)};
        }
        if (slots == 0 && *total != 0) {
            device.assembler.reset();
            ++stats_.rejected_packets;
            continue;
        }
        auto frame = device.assembler.accept(*total, scan, std::span(contacts).first(slots),
                                             micros(started.time_since_epoch()), shift);
        const auto elapsed = micros(Clock::now() - packet_started);
        stats_.total_microseconds += elapsed;
        stats_.peak_microseconds = std::max(stats_.peak_microseconds, elapsed);
        if (frame) {
            ++stats_.decoded_frames;
            receiver(context, raw->header.hDevice, *frame);
        }
    }
}

void RawTouchpad::reset_stats() {
    stats_ = {};
    discard_partial_frames();
}

void RawTouchpad::discard_partial_frames() {
    for (auto& [handle, device] : devices_) {
        device.assembler.reset();
    }
}

std::wstring RawTouchpad::describe() const {
    if (devices_.empty()) {
        return L"No touchpad collection found in the Raw Input device list.";
    }
    std::wostringstream out;
    for (const auto& [handle, device] : devices_) {
        out << (device.name.empty() ? L"Unnamed touchpad" : device.name) << L"   "
            << device.slots.size() << L" contact slots per report"
            << (device.has_scan_time ? L"   scan time available" : L"") << L"\n";
    }
    return out.str();
}

}  // namespace cad
