#include "raw_touchpad.hpp"

#include <shellapi.h>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>

namespace {

using Clock = std::chrono::steady_clock;
using RegisterWindow = BOOL (WINAPI*)(HWND, BOOL);
using GetTouchpadFrame = BOOL (WINAPI*)(UINT32, UINT32*, POINTER_TOUCH_INFO*);
constexpr auto touchpad_type = static_cast<POINTER_INPUT_TYPE>(5);  // PT_TOUCHPAD
struct SyntheticParams {
    POINTER_INPUT_TYPE type;
    ULONG max_count;
    POINTER_FEEDBACK_MODE feedback;
    HMONITOR monitor;
    ULONG width;
    ULONG height;
    ULONG options;
};
using CreateTouchpad = HSYNTHETICPOINTERDEVICE (WINAPI*)(const SyntheticParams*);

template <class Function>
Function resolve(HMODULE dll, const char* name, WORD ordinal = 0) {
    FARPROC address = GetProcAddress(dll, name);
    if (!address && ordinal) {
        address = GetProcAddress(dll, MAKEINTRESOURCEA(ordinal));
    }
    return std::bit_cast<Function>(address);
}

enum class Mode { legacy, forward, consume };

struct Observations {
    std::uint64_t foreground{};
    std::uint64_t background{};
    std::uint64_t two_fingers{};
    std::uint64_t diagonal{};
    std::uint64_t pinch{};
    std::uint64_t pointer_messages{};
    std::uint64_t pointer_frames{};
    std::uint64_t vertical{};
    std::uint64_t horizontal{};
    std::uint64_t control_wheel{};
    std::uint64_t hook_wheel{};
    std::uint64_t hook_blocked{};
    double peak_hz{};
    std::uint64_t scan_intervals{};
    std::uint64_t scan_ticks{};
};

class Probe {
public:
    Probe() {
        auto dll = GetModuleHandleW(L"user32.dll");
        registration_ = resolve<RegisterWindow>(dll, "RegisterTouchpadCapableWindow", 2689);
        touchpad_frame_ = resolve<GetTouchpadFrame>(dll, "GetPointerFrameTouchpadInfo", 2693);
        create_touchpad_ = resolve<CreateTouchpad>(dll, "CreateSyntheticPointerDevice2");
    }

    bool open_record(const std::filesystem::path& path) {
        record_.open(path);
        record_.imbue(std::locale::classic());
        record_ << std::setprecision(12)
                << "sequence,microseconds,source,device,scan_time,shift,id,x,y,down,confident\n";
        return record_.good();
    }

    std::filesystem::path summary_path;
    bool inventory{};

    LRESULT message(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        switch (message) {
        case WM_CREATE:
            window_ = window;
            raw_ok_ = raw_.start(window);
            raw_error_ = raw_ok_ ? 0 : GetLastError();
            if (!inventory) {
                hook_ = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook, GetModuleHandleW(nullptr), 0);
                SetTimer(window, 1, 150, nullptr);
            }
            return 0;
        case WM_INPUT:
            raw_.receive(reinterpret_cast<HRAWINPUT>(lp), this,
                [](void* probe, HANDLE device, const cad::Frame& frame) {
                    static_cast<Probe*>(probe)->on_frame(device, frame);
                });
            break;  // DefWindowProc releases foreground Raw Input storage.
        case WM_INPUT_DEVICE_CHANGE:
            raw_.device_change(wp, reinterpret_cast<HANDLE>(lp));
            if (wp == GIDC_REMOVAL && raw_device_ == reinterpret_cast<HANDLE>(lp)) {
                last_ = {};
                raw_device_ = nullptr;
            }
            return 0;
        case WM_POINTERDOWN:
        case WM_POINTERUPDATE:
        case WM_POINTERUP: {
            const auto id = GET_POINTERID_WPARAM(wp);
            POINTER_INPUT_TYPE type{};
            if (GetPointerType(id, &type) && type == touchpad_type) {
                ++observed_.pointer_messages;
                if (touchpad_frame_) {
                    inspect_pointer(id);
                }
                if (mode_ == Mode::consume) {
                    return 0;
                }
            }
            break;
        }
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            if (message == WM_MOUSEWHEEL) {
                ++observed_.vertical;
            } else {
                ++observed_.horizontal;
            }
            if ((GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0) {
                ++observed_.control_wheel;
            }
            return 0;
        case WM_KEYDOWN:
            if ((lp & (1LL << 30)) == 0) {
                key(wp);
            }
            return 0;
        case WM_TIMER: {
            if (wp == 2) {
                inject_frame();
                return 0;
            }
            const auto now = Clock::now();
            const double seconds = std::chrono::duration<double>(now - rate_start_).count();
            if (seconds >= 1.0) {
                hz_ = (raw_.stats().decoded_frames - rate_frames_) / seconds;
                observed_.peak_hz = std::max(observed_.peak_hz, hz_);
                rate_start_ = now;
                rate_frames_ = raw_.stats().decoded_frames;
            }
            if (!summary_path.empty()) {
                write_summary();
            }
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        case WM_PAINT:
            paint();
            return 0;
        case WM_DESTROY:
            stop_injection();
            if (hook_) {
                UnhookWindowsHookEx(hook_);
            }
            if (mode_ != Mode::legacy) {
                registration_(window, FALSE);
            }
            write_summary();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(window, message, wp, lp);
    }

    static Probe* active;

private:
    static LRESULT CALLBACK mouse_hook(int code, WPARAM wp, LPARAM lp) {
        auto& probe = *active;
        if (code == HC_ACTION && (wp == WM_MOUSEWHEEL || wp == WM_MOUSEHWHEEL) &&
            GetForegroundWindow() == probe.window_) {
            const auto* event = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
            if (WindowFromPoint(event->pt) == probe.window_) {
                ++probe.observed_.hook_wheel;
                if (probe.block_wheel_ && !(event->flags & LLMHF_INJECTED)) {
                    ++probe.observed_.hook_blocked;
                    return 1;
                }
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    void key(WPARAM key) {
        switch (key) {
        case VK_F1: set_mode(Mode::legacy); break;
        case VK_F2: set_mode(Mode::forward); break;
        case VK_F3: set_mode(Mode::consume); break;
        case VK_F4:
            if (hook_) {
                block_wheel_ = !block_wheel_;
            }
            break;
        case VK_F5: start_injection(); break;
        case 'R': write_summary(true); reset(); break;
        case VK_ESCAPE: DestroyWindow(window_); break;
        }
    }

    bool cursor_in_test_window() const {
        POINT cursor{};
        return GetForegroundWindow() == window_ && GetCursorPos(&cursor) &&
               WindowFromPoint(cursor) == window_;
    }

    void start_injection() {
        if (synthetic_ || !cursor_in_test_window()) {
            return;
        }
        constexpr SyntheticParams params{touchpad_type, 2, POINTER_FEEDBACK_NONE, nullptr,
                                         10'000, 6'000, 0x1 | 0x2};
        synthetic_ = create_touchpad_ ? create_touchpad_(&params) : nullptr;
        if (!synthetic_) {
            injection_error_ = create_touchpad_ ? GetLastError() : ERROR_PROC_NOT_FOUND;
            return;
        }
        phase_ = 0;
        injected_ = 0;
        injection_error_ = 0;
        if (!SetTimer(window_, 2, 12, nullptr)) {
            injection_error_ = GetLastError();
            stop_injection();
        }
    }

    void inject_frame() {
        if (!synthetic_ || !cursor_in_test_window()) {
            stop_injection();
            return;
        }
        constexpr int steps = 30;
        std::array<POINTER_TYPE_INFO, 2> pointers{};
        for (std::size_t i = 0; i < pointers.size(); ++i) {
            auto& pointer = pointers[i];
            pointer.type = touchpad_type;
            auto& info = pointer.touchInfo.pointerInfo;
            info.pointerType = touchpad_type;
            info.pointerId = static_cast<UINT32>(i);
            info.pointerFlags = POINTER_FLAG_CONFIDENCE;
            if (phase_ < steps) {
                info.pointerFlags |= POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
            }
            info.dwTime = static_cast<DWORD>(1 + phase_ * 12);
            info.ptHimetricLocation = {2'500 + static_cast<LONG>(i) * 2'500 + phase_ * 30,
                                       1'100 + phase_ * 95};
        }
        if (!InjectSyntheticPointerInput(synthetic_, pointers.data(), static_cast<UINT32>(pointers.size()))) {
            injection_error_ = GetLastError();
            stop_injection();
            return;
        }
        ++injected_;
        if (phase_++ >= steps) {
            stop_injection();
        }
    }

    void stop_injection() {
        if (synthetic_) {
            KillTimer(window_, 2);
            DestroySyntheticPointerDevice(synthetic_);
            synthetic_ = nullptr;
        }
    }

    void set_mode(Mode mode) {
        if (!registration_) {
            registration_error_ = ERROR_PROC_NOT_FOUND;
            return;
        }
        if ((mode == Mode::legacy) != (mode_ == Mode::legacy) &&
            !registration_(window_, mode != Mode::legacy)) {
            registration_error_ = GetLastError();
            return;
        }
        mode_ = mode;
        registration_error_ = 0;
    }

    void reset() {
        raw_.reset_stats();
        observed_ = {};
        last_ = {};
        last_pointer_device_ = nullptr;
        last_pointer_frame_ = 0;
        rate_start_ = Clock::now();
        rate_frames_ = 0;
        hz_ = 0;
    }

    void inspect_pointer(UINT32 id) {
        std::array<POINTER_TOUCH_INFO, 32> pointers{};
        UINT32 count = static_cast<UINT32>(pointers.size());
        if (!touchpad_frame_(id, &count, pointers.data()) || count == 0 || count > pointers.size()) {
            return;
        }
        const auto& first = pointers[0].pointerInfo;
        if (first.frameId == last_pointer_frame_ && first.sourceDevice == last_pointer_device_) {
            return;
        }
        last_pointer_frame_ = first.frameId;
        last_pointer_device_ = first.sourceDevice;
        ++observed_.pointer_frames;
    }

    void on_frame(HANDLE device, const cad::Frame& frame) {
        ++(GetForegroundWindow() == window_ ? observed_.foreground : observed_.background);
        if (raw_device_ == device && frame.scan_time && last_.scan_time) {
            const auto delta = static_cast<std::uint16_t>(*frame.scan_time - *last_.scan_time);
            if (delta > 0 && delta <= 500) {
                ++observed_.scan_intervals;
                observed_.scan_ticks += delta;
            }
        }
        const auto two = [](const cad::Frame& value) {
            std::array<const cad::Contact*, 2> result{};
            std::size_t n{};
            for (std::size_t i = 0; i < value.count; ++i) {
                const auto& contact = value.contacts[i];
                if (!contact.down || !contact.confident) {
                    continue;
                }
                if (n == result.size()) {
                    return decltype(result){};
                }
                result[n++] = &contact;
            }
            if (n == 2 && result[0]->id > result[1]->id) {
                std::swap(result[0], result[1]);
            }
            return result;
        };
        const auto pair = two(frame);
        if (pair[1]) {
            ++observed_.two_fingers;
            const auto previous = two(last_);
            if (previous[1] && raw_device_ == device && pair[0]->id == previous[0]->id &&
                pair[1]->id == previous[1]->id) {
                const double dx = (pair[0]->x + pair[1]->x - previous[0]->x - previous[1]->x) / 2;
                const double dy = (pair[0]->y + pair[1]->y - previous[0]->y - previous[1]->y) / 2;
                if (std::abs(dx) > 0.0005 && std::abs(dy) > 0.0005) {
                    ++observed_.diagonal;
                }
                const auto distance = [](const auto& p) {
                    return std::hypot(p[0]->x - p[1]->x, p[0]->y - p[1]->y);
                };
                if (std::abs(distance(pair) - distance(previous)) > 0.002) {
                    ++observed_.pinch;
                }
            }
        }
        last_ = frame;
        raw_device_ = device;
        if (record_.is_open() && record_.good()) {
            const auto [it, added] = device_ids_.try_emplace(device, device_ids_.size() + 1);
            const auto write_prefix = [&] {
                record_ << sequence_ << ',' << frame.microseconds << ",raw," << it->second << ',';
                if (frame.scan_time) {
                    record_ << *frame.scan_time;
                }
                record_ << ',' << frame.shift << ',';
            };
            ++sequence_;
            if (frame.count == 0) {
                write_prefix();
                record_ << ",,,,\n";
            }
            for (std::size_t i = 0; i < frame.count; ++i) {
                const auto& c = frame.contacts[i];
                write_prefix();
                record_ << c.id << ',' << c.x << ',' << c.y << ',' << c.down << ',' << c.confident << '\n';
            }
        }
    }

    std::wstring report() const {
        const auto& raw = raw_.stats();
        std::wostringstream text;
        text << raw_.describe() << L"\nRaw Input registration: " << (raw_ok_ ? L"OK" : L"failed");
        if (raw_error_) {
            text << L" (" << raw_error_ << L")";
        }
        text << L"    Pointer registration export: " << (registration_ ? L"available" : L"missing")
             << L"    Frame query: " << (touchpad_frame_ ? L"available" : L"missing") << L"\nMode: ";
        switch (mode_) {
        case Mode::legacy: text << L"Legacy"; break;
        case Mode::forward: text << L"Pointer forwarding"; break;
        case Mode::consume: text << L"Pointer consumption"; break;
        }
        if (registration_error_) {
            text << L"    Registration error: " << registration_error_;
        }
        text << L"    Wheel hook: " << (!hook_ ? L"unavailable" : block_wheel_ ? L"blocking test" : L"observe")
             << L"\n\nRaw packets: " << raw.packets << L"    Frames: " << raw.decoded_frames
             << L"    Rejected packets: " << raw.rejected_packets
             << L"\nForeground frames: " << observed_.foreground << L"    Background frames: " << observed_.background
             << L"\nTwo contacts: " << observed_.two_fingers << L"    Diagonal samples: " << observed_.diagonal
             << L"    Separation changes: " << observed_.pinch
             << L"\nPointer messages: " << observed_.pointer_messages << L"    Pointer frames queried: "
             << observed_.pointer_frames
             << L"\nWindow wheel V/H/Ctrl: " << observed_.vertical << L" / " << observed_.horizontal << L" / "
             << observed_.control_wheel << L"    Hook seen/blocked: " << observed_.hook_wheel << L" / " << observed_.hook_blocked
             << std::fixed << std::setprecision(1)
             << L"\nRaw frames/s (last/peak): " << hz_ << L" / " << observed_.peak_hz
             << L"    Scan cadence: ";
        if (observed_.scan_ticks) {
            text << 10'000.0 * observed_.scan_intervals / observed_.scan_ticks << L" Hz";
        } else {
            text << L"--";
        }
        text << L"\nRaw read/parse peak: " << raw.peak_microseconds << L" us"
             << L"    Contact recording: " << (!record_.is_open() ? L"off" : record_ ? L"ON" : L"write failed")
             << L"\nSynthetic frames sent: " << injected_;
        if (injection_error_) {
            text << L"    Injection error: " << injection_error_;
        }
        return text.str();
    }

    void write_summary(bool snapshot = false) const {
        if (!summary_path.empty()) {
            auto path = summary_path;
            if (snapshot) {
                path += L".history.txt";
            }
            std::ofstream out(path, snapshot ? std::ios::app : std::ios::out);
            const std::wstring value = report();
            const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                                  nullptr, 0, nullptr, nullptr);
            std::string utf8(count, '\0');
            WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                utf8.data(), count, nullptr, nullptr);
            out << utf8 << (snapshot ? "\n\n" : "\n");
        }
    }

    void paint() {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window_, &paint);
        RECT client{};
        GetClientRect(window_, &client);
        FillRect(dc, &client, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
        SetBkMode(dc, TRANSPARENT);
        const auto font = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
        RECT content{18, 14, client.right - 18, client.bottom};
        const std::wstring title = L"F1  Legacy    F2  Forward pointers    F3  Consume pointers    F4  Test wheel hook\n"
                                   L"F5  Synthetic swipe    R  Save counters and reset    Esc  Close\n\n" + report();
        DrawTextW(dc, title.c_str(), -1, &content, DT_LEFT | DT_NOPREFIX | DT_WORDBREAK | DT_CALCRECT);
        DrawTextW(dc, title.c_str(), -1, &content, DT_LEFT | DT_NOPREFIX | DT_WORDBREAK);
        RECT pad{18, content.bottom + 14, client.right - 18, client.bottom - 18};
        if (pad.bottom > pad.top + 20 && pad.right > pad.left + 20) {
            FrameRect(dc, &pad, reinterpret_cast<HBRUSH>(COLOR_WINDOWFRAME + 1));
            for (std::size_t i = 0; i < last_.count; ++i) {
                const auto& contact = last_.contacts[i];
                if (contact.down) {
                    const auto x = pad.left + 8 + static_cast<LONG>(contact.x * (pad.right - pad.left - 16));
                    const auto y = pad.top + 8 + static_cast<LONG>(
                        std::clamp(contact.y, 0.0, 1.0) * (pad.bottom - pad.top - 16));
                    Ellipse(dc, x - 6, y - 6, x + 6, y + 6);
                    const auto id = std::to_wstring(contact.id);
                    TextOutW(dc, x + 9, y - 7, id.c_str(), static_cast<int>(id.size()));
                }
            }
        }
        SelectObject(dc, font);
        EndPaint(window_, &paint);
    }

    HWND window_{};
    HHOOK hook_{};
    RegisterWindow registration_{};
    GetTouchpadFrame touchpad_frame_{};
    CreateTouchpad create_touchpad_{};
    HSYNTHETICPOINTERDEVICE synthetic_{};
    int phase_{};
    int injected_{};
    DWORD injection_error_{};
    Mode mode_{};
    DWORD registration_error_{};
    bool raw_ok_{};
    DWORD raw_error_{};
    bool block_wheel_{};
    cad::RawTouchpad raw_;
    Observations observed_;
    cad::Frame last_;
    HANDLE raw_device_{};
    HANDLE last_pointer_device_{};
    UINT32 last_pointer_frame_{};
    std::ofstream record_;
    std::map<HANDLE, std::size_t> device_ids_;
    std::uint64_t sequence_{};
    Clock::time_point rate_start_{Clock::now()};
    std::uint64_t rate_frames_{};
    double hz_{};
};

Probe* Probe::active{};

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    return Probe::active->message(hwnd, message, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    Probe probe;
    Probe::active = &probe;
    int count{};
    auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args) {
        return 1;
    }
    bool valid = true;
    for (int i = 1; i < count && valid; ++i) {
        const std::wstring_view arg = args[i];
        if (arg == L"--inventory") {
            probe.inventory = true;
        } else if (arg == L"--summary" && i + 1 < count) {
            probe.summary_path = args[++i];
            valid = std::ofstream(probe.summary_path).good();
        } else if (arg == L"--record" && i + 1 < count) {
            valid = probe.open_record(args[++i]);
        } else {
            valid = false;
        }
    }
    LocalFree(args);
    if (!valid || (probe.inventory && probe.summary_path.empty())) {
        MessageBoxW(nullptr, L"Usage: trackpad-probe [--summary PATH] [--record PATH]\n"
                             L"Inventory only: trackpad-probe --inventory --summary PATH",
                    L"Trackpad input diagnostic", MB_OK | MB_ICONERROR);
        return 2;
    }
    const wchar_t* name = L"TrackpadInputDiagnostic";
    WNDCLASSW type{};
    type.hInstance = instance;
    type.lpszClassName = name;
    type.lpfnWndProc = window_proc;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassW(&type)) {
        return 3;
    }
    auto window = CreateWindowW(name, L"Trackpad Input Diagnostic", WS_OVERLAPPEDWINDOW,
                                 CW_USEDEFAULT, CW_USEDEFAULT, 750, 530, nullptr, nullptr, instance, nullptr);
    if (!window) {
        return 4;
    }
    if (probe.inventory) {
        DestroyWindow(window);
        return 0;
    }
    ShowWindow(window, show);
    MSG message{};
    int result{};
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return result < 0 ? 5 : 0;
}
