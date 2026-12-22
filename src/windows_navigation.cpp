#include "camera_motion.hpp"
#include "camera_wakeup.hpp"
#include "input_sequence.hpp"
#include "navigation_backend.hpp"
#include "raw_touchpad.hpp"

#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <memory>
#include <utility>

namespace {

constexpr UINT_PTR subclass_id = 0x544344;
constexpr UINT_PTR tick_id = 0x544345;
constexpr UINT_PTR sample_tick_id = 0x544346;
constexpr UINT_PTR delivery_tick_id = 0x544347;
constexpr int emergency_id = 0x5443;
constexpr int sample_id = 0x5444;
constexpr int pinch_sample_id = 0x5445;
constexpr int orbit_sample_id = 0x5446;
constexpr auto touchpad = static_cast<POINTER_INPUT_TYPE>(5);
enum class Sample { pan, pinch, orbit };
using Clock = std::chrono::steady_clock;
using RegisterThread = BOOL (WINAPI*)(BOOL);
using GetTouchpadFrame = BOOL (WINAPI*)(UINT32, UINT32*, POINTER_TOUCH_INFO*);
using CameraUpdate = BOOL (*)(int, double, double, double, HWND, LONG, LONG);
struct SyntheticParams {
    POINTER_INPUT_TYPE type;
    ULONG count;
    POINTER_FEEDBACK_MODE feedback;
    HMONITOR monitor;
    ULONG width;
    ULONG height;
    ULONG options;
};
using CreateTouchpad = HSYNTHETICPOINTERDEVICE (WINAPI*)(const SyntheticParams*);

std::uint64_t now() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

bool shift_held() {
    return (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
}

template<class Function>
Function user32(const char* name, WORD ordinal) {
    const auto module = GetModuleHandleW(L"user32.dll");
    auto address = GetProcAddress(module, name);
    if (!address && ordinal) {
        address = GetProcAddress(module, MAKEINTRESOURCEA(ordinal));
    }
    return std::bit_cast<Function>(address);
}

struct Profile {
    double pan_pixels;
    double orbit_pixels;
    double wheel_detents;
    double smoothing;
    int arbitration;
    int inertia_mask;
    int diagnostics;
};

bool navigation_suspended{};

struct Counters {
    std::uint64_t pointer_messages{};
    std::uint64_t accepted_frames{};
    std::uint64_t claimed_gestures{};
    std::uint64_t camera_updates{};
    std::uint64_t camera_failures{};
    std::uint64_t down_messages{};
    std::uint64_t out_of_bounds{};
    std::uint64_t other_window{};
    std::uint64_t modal_or_mouse{};
    std::uint64_t synthetic_frames{};
    std::uint64_t synthetic_error{};
    std::uint64_t camera_peak_microseconds{};
    std::uint64_t queued_pointers{};
    std::uint64_t frame_query_failures{};
    std::uint64_t frame_query_error{};
    std::uint64_t interrupted_streams{};
    std::uint64_t raw_available{};
    std::uint64_t raw_frames{};
    std::uint64_t raw_gestures{};
    std::uint64_t pan_updates{};
    std::uint64_t orbit_updates{};
    std::uint64_t zoom_updates{};
    std::uint64_t shift_frames{};
    std::uint64_t camera_queue_peak_microseconds{};
    std::uint64_t camera_total_microseconds{};
    std::uint64_t stale_input_frames{};
    std::uint64_t stale_camera_batches{};
    std::uint64_t camera_updates_over_17ms{};
    std::uint64_t camera_updates_over_33ms{};
    std::uint64_t raw_decode_peak_microseconds{};
    std::uint64_t command_boundaries{};
    std::uint64_t owned_foreground_updates{};
    std::uint64_t first_camera_microseconds{};
    std::uint64_t first_camera_after_command_peak_microseconds{};
};

struct HealthCounters {
    std::uint64_t raw_pointer_fallbacks{};
    std::uint64_t recovered_stalls{};
    std::uint64_t pruned_held_pointers{};
    std::uint64_t pruned_targets{};
    std::uint64_t geometry_updates{};
    std::uint64_t hotkey_failures{};
    std::uint64_t raw_class_reused{};
    std::uint64_t raw_registration_lost{};
};

HWND fusion_canvas_at(HWND root, POINT screen) {
    HWND canvas = WindowFromPoint(screen);
    if (canvas && GetAncestor(canvas, GA_ROOT) == root) {
        return canvas;
    }
    // During startup another window can cover the center of Fusion. Search
    // within Fusion's own window until the point has no deeper child.
    canvas = root;
    for (POINT client = screen; ScreenToClient(canvas, &client); client = screen) {
        const HWND child = ChildWindowFromPointEx(canvas, client,
            CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (!child || child == canvas) {
            break;
        }
        canvas = child;
    }
    return canvas;
}

bool compute_fusion_area(HWND window, RECT& area, POINT& center) {
    RECT client{};
    POINT origin{};
    if (!window || !IsWindowVisible(window) || !IsWindowEnabled(window) || IsIconic(window) ||
        !GetClientRect(window, &client) || !ClientToScreen(window, &origin)) {
        return false;
    }
    // Fusion's viewport API and Win32 can use different screen units at high
    // DPI. Use Win32 client coordinates for hit testing throughout this bridge.
    area = {origin.x + client.right * 28 / 100, origin.y + client.bottom * 25 / 100,
            origin.x + client.right * 85 / 100, origin.y + client.bottom * 85 / 100};
    if (area.left >= area.right || area.top >= area.bottom) {
        return false;
    }
    center = {area.left + (area.right - area.left) / 2, area.top + (area.bottom - area.top) / 2};
    return true;
}

// Deliver Fusion's native mouse conventions to the same in-process window. The
// synthetic coordinates stay local to Fusion and no global button state is set.
class FusionMouse final : public cad::NavigationBackend {
public:
    FusionMouse(HWND window, Profile profile) : window_(window), profile_(profile) {}

    cad::Capabilities capabilities() const override {
        using enum cad::Support;
        return {emulated, emulated, emulated, native, unavailable, emulated};
    }

    void anchor(POINT point, RECT screen) {
        POINT upper{screen.left, screen.top};
        POINT lower{screen.right, screen.bottom};
        POINT cursor = point;
        if (!ScreenToClient(window_, &upper) || !ScreenToClient(window_, &lower) ||
            !ScreenToClient(window_, &cursor)) {
            return;
        }
        area_ = {upper.x, upper.y, lower.x, lower.y};
        anchor_ = cursor;
        wheel_anchor_ = point;
    }

    void apply(const cad::Navigation& motion) override {
        if (motion.translation.x != 0 || motion.translation.y != 0) {
            if (carry_drag_ != motion.drag) {
                finish();
                carry_ = {};
                carry_drag_ = motion.drag;
            }
            const double gain = motion.drag == cad::Drag::orbit ? profile_.orbit_pixels : profile_.pan_pixels;
            carry_.x += motion.translation.x * gain;
            carry_.y += motion.translation.y * gain;
            const auto dx = static_cast<LONG>(std::trunc(carry_.x));
            const auto dy = static_cast<LONG>(std::trunc(carry_.y));
            if (dx != 0 || dy != 0) {
                if (active_ == cad::Drag::none) {
                    start(motion.drag);
                }
                POINT next{point_.x + dx, point_.y + dy};
                if (!PtInRect(&area_, next)) {
                    finish();
                    start(motion.drag);
                    next = {std::clamp(point_.x + dx, area_.left, area_.right - 1),
                            std::clamp(point_.y + dy, area_.top, area_.bottom - 1)};
                }
                point_ = next;
                emit(WM_MOUSEMOVE, keys(active_) | MK_MBUTTON, point_);
                carry_.x -= dx;
                carry_.y -= dy;
            }
        }
        wheel_ += motion.log_zoom * profile_.wheel_detents;
        if (std::abs(wheel_) >= 1) {
            const auto detents = static_cast<SHORT>(std::clamp(std::trunc(wheel_), -5.0, 5.0));
            finish();
            emit(WM_MOUSEWHEEL, MAKEWPARAM(0, detents * WHEEL_DELTA), wheel_anchor_);
            wheel_ -= detents;
        }
    }

    void finish() override {
        if (active_ != cad::Drag::none) {
            const auto drag = active_;
            active_ = cad::Drag::none;
            emit(WM_MBUTTONUP, keys(drag), point_);
        }
    }

    void cancel() override {
        finish();
        carry_ = {};
        carry_drag_ = cad::Drag::none;
        wheel_ = 0;
    }

    bool emitting() const { return emitting_; }

private:
    static WPARAM keys(cad::Drag drag) { return drag == cad::Drag::orbit ? MK_SHIFT : 0; }

    void start(cad::Drag drag) {
        point_ = anchor_;
        active_ = drag;
        emit(WM_MBUTTONDOWN, keys(drag) | MK_MBUTTON, point_);
    }

    void emit(UINT message, WPARAM keys, POINT point) {
        emitting_ = true;
        SendMessageW(window_, message, keys, MAKELPARAM(point.x, point.y));
        emitting_ = false;
    }

    HWND window_;
    Profile profile_;
    POINT anchor_{};
    POINT point_{};
    POINT wheel_anchor_{};
    RECT area_{};
    cad::Drag active_{};
    cad::Drag carry_drag_{};
    cad::Vector carry_{};
    double wheel_{};
    bool emitting_{};
};

cad::GestureSettings settings(Profile profile) {
    cad::GestureSettings config;
    config.smoothing_hz = profile.smoothing;
    config.arbitration = static_cast<cad::Arbitration>(profile.arbitration);
    config.pan.inertia.enabled = (profile.inertia_mask & 1) != 0;
    config.orbit.inertia.enabled = (profile.inertia_mask & 2) != 0;
    config.zoom.inertia.enabled = (profile.inertia_mask & 4) != 0;
    config.exclusive_orbit = true;
    config.reject_pan_spikes = true;
    return config;
}

class Receiver : public std::enable_shared_from_this<Receiver> {
public:
    Receiver(HWND root, HWND canvas, RECT screen, Profile profile, CameraUpdate camera, bool exact_view = false)
        : window_(root), canvas_(canvas), area_(screen), backend_(canvas, profile), engine_(settings(profile)),
          diagnostics_(profile.diagnostics != 0), camera_(camera),
          camera_without_inertia_(camera && profile.inertia_mask == 0), exact_view_(exact_view) {}

    ~Receiver() { detach(); }

    DWORD attach() {
        if (!register_thread_ || !get_frame_) {
            return ERROR_PROC_NOT_FOUND;
        }
        motion_message_ = RegisterWindowMessageW(L"TrackpadCAD.FlushNavigation.1");
        if (!motion_message_) {
            return GetLastError();
        }
        if (!SetWindowSubclass(window_, dispatch, subclass_id, reinterpret_cast<DWORD_PTR>(this))) {
            return ERROR_NOT_SUPPORTED;
        }
        subclassed_ = true;
        if (camera_) {
            wake_message_ = RegisterWindowMessageW(L"TrackpadCAD.CameraDeadline.1");
            if (wake_message_) {
                camera_wakeup_.open(window_, wake_message_, reinterpret_cast<WPARAM>(this));
            }
        }
        constexpr UINT mods = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT;
        hotkey_ = RegisterHotKey(window_, emergency_id, mods, exact_view_ ? VK_F8 : VK_F12);
        if (!hotkey_) {
            // Do not refuse to attach if another app or stale registration owns the hotkey.
            ++health_.hotkey_failures;
        }
        if (diagnostics_) {
            sample_hotkey_ = RegisterHotKey(window_, sample_id, mods, exact_view_ ? VK_F7 : VK_F11);
            pinch_sample_hotkey_ = RegisterHotKey(window_, pinch_sample_id, mods, exact_view_ ? VK_F6 : VK_F10);
            orbit_sample_hotkey_ = RegisterHotKey(window_, orbit_sample_id, mods, exact_view_ ? VK_F5 : VK_F9);
        }
        // Thread registration is reference-counted, so disabling the bridge
        // restores Fusion's prior registration even if it already used the API.
        if (!register_thread_(TRUE)) {
            return GetLastError();
        }
        registered_ = true;
        listener_ = this;
        queue_hook_ = SetWindowsHookExW(WH_GETMESSAGE, observe_queue, nullptr, GetCurrentThreadId());
        if (!queue_hook_) {
            return GetLastError();
        }
        attach_raw();
        return ERROR_SUCCESS;
    }

    void detach() {
        camera_wakeup_.close();
        stop_sample();
        cancel_motion();
        detach_raw();
        if (queue_hook_) {
            UnhookWindowsHookEx(queue_hook_);
            queue_hook_ = nullptr;
        }
        if (listener_ == this) {
            listener_ = nullptr;
        }
        if (registered_) {
            register_thread_(FALSE);
            registered_ = false;
        }
        if (hotkey_) {
            UnregisterHotKey(window_, emergency_id);
            hotkey_ = false;
        }
        if (sample_hotkey_) {
            UnregisterHotKey(window_, sample_id);
            sample_hotkey_ = false;
        }
        if (pinch_sample_hotkey_) {
            UnregisterHotKey(window_, pinch_sample_id);
            pinch_sample_hotkey_ = false;
        }
        if (orbit_sample_hotkey_) {
            UnregisterHotKey(window_, orbit_sample_id);
            orbit_sample_hotkey_ = false;
        }
        for (auto& target : targets_) {
            if (target) {
                RemoveWindowSubclass(target, dispatch, subclass_id);
                target = nullptr;
            }
        }
        if (subclassed_) {
            RemoveWindowSubclass(window_, dispatch, subclass_id);
            subclassed_ = false;
        }
    }

    bool active() const { return subclassed_ && (exact_view_ ? IsWindow(canvas_) : IsWindow(window_)); }

    void command_boundary() {
        if (!subclassed_ || !camera_) {
            return;
        }
        ++counters_.command_boundaries;
        cancel_motion();
        sequence_.raw_contacts = 0;
        // Keep consuming the old pointer sequence, but let the next DOWN
        // reacquire even if Fusion discarded the old sequence's UP messages.
        restart_pointer_on_down_ = true;
        pointer_drives_motion_ = false;
        camera_cost_ = cad::initial_camera_cost;
        next_delivery_ = 0;
        awaiting_command_camera_ = true;
    }

    Counters counters() const {
        auto snapshot = counters_;
        snapshot.raw_decode_peak_microseconds = raw_.stats().peak_microseconds;
        return snapshot;
    }

    HealthCounters health() const { return health_; }

    std::uint64_t gesture_id() const { return counters_.claimed_gestures; }

    const cad::BatchLatency& latency(bool first_orbit) const { return first_orbit ? orbit_latency_ : latency_; }

    void set_speed_curves(cad::SpeedCurve pan, cad::SpeedCurve zoom) {
        if (camera_) {
            command_boundary();
        } else {
            cancel_motion();
        }
        engine_.set_speed_curves(pan, zoom);
    }

private:
    static constexpr auto raw_class = L"TrackpadCADFusionRawInput";

    static std::vector<RAWINPUTDEVICE> registrations() {
        UINT count{};
        if (GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) == UINT(-1) || count == 0) {
            return {};
        }
        std::vector<RAWINPUTDEVICE> list(count);
        const auto found = GetRegisteredRawInputDevices(list.data(), &count, sizeof(RAWINPUTDEVICE));
        if (found != UINT(-1) && found <= list.size()) {
            list.resize(found);
        }
        return list;
    }

    void attach_raw() {
        const auto list = registrations();
        if (std::any_of(list.begin(), list.end(), [](const auto& entry) {
            return entry.usUsagePage == 0x0d && (entry.usUsage == 0x05 || (entry.dwFlags & RIDEV_PAGEONLY));
        })) {
            return;
        }
        WNDCLASSW type{};
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = raw_class;
        type.lpfnWndProc = process_raw_message;
        if (RegisterClassW(&type)) {
            raw_class_registered_ = true;
        } else if (GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            ++health_.raw_class_reused;
        } else {
            return;
        }
        raw_window_ = CreateWindowW(raw_class, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, type.hInstance, this);
        if (raw_window_ && raw_.start(raw_window_)) {
            counters_.raw_available = 1;
        }
    }

    void detach_raw() {
        if (raw_window_) {
            if (counters_.raw_available && raw_registration_is_current()) {
                const RAWINPUTDEVICE removal{0x0d, 0x05, RIDEV_REMOVE, nullptr};
                RegisterRawInputDevices(&removal, 1, sizeof(removal));
            }
            DestroyWindow(raw_window_);
            raw_window_ = nullptr;
        }
        if (raw_class_registered_) {
            UnregisterClassW(raw_class, GetModuleHandleW(nullptr));
            raw_class_registered_ = false;
        }
    }

    bool raw_registration_is_current() const {
        UINT count = 32;
        std::array<RAWINPUTDEVICE, 32> list{};
        const auto found = GetRegisteredRawInputDevices(list.data(), &count, sizeof(RAWINPUTDEVICE));
        if (found == UINT(-1) || found > list.size()) {
            return false;
        }
        return std::any_of(list.begin(), list.begin() + found, [&](const auto& entry) {
            return entry.usUsagePage == 0x0d && entry.usUsage == 0x05 && entry.hwndTarget == raw_window_;
        });
    }

    static LRESULT CALLBACK process_raw_message(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<Receiver*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && message == WM_INPUT) {
            const auto keep_alive = self->weak_from_this().lock();
            if (!keep_alive) {
                return DefWindowProcW(hwnd, message, wp, lp);
            }
            const auto age = GetTickCount() - static_cast<DWORD>(GetMessageTime());
            if (age > 45 && age < 0x80000000) {
                // A busy renderer can leave a backlog of old hardware reports.
                // Resume from fresh contacts instead of replaying that movement.
                ++self->counters_.stale_input_frames;
                if (!self->discarding_stale_input_) {
                    self->raw_.discard_partial_frames();
                    if (!self->pointer_drives_motion_ && !self->sample_device_ && self->sequence_.rebase_raw()) {
                        self->reset_motion();
                    }
                    self->discarding_stale_input_ = true;
                }
            } else {
                self->discarding_stale_input_ = false;
                self->raw_.receive(reinterpret_cast<HRAWINPUT>(lp), self,
                    [](void* receiver, HANDLE device, const cad::Frame& frame) {
                        static_cast<Receiver*>(receiver)->contact_frame(device, frame);
                    });
            }
        } else if (self && message == WM_INPUT_DEVICE_CHANGE) {
            const auto device = reinterpret_cast<HANDLE>(lp);
            self->raw_.device_change(wp, device);
            if (wp == GIDC_REMOVAL && device == self->raw_device_) {
                self->cancel_motion();
                self->raw_device_ = nullptr;
            }
        }
        return DefWindowProcW(hwnd, message, wp, lp);
    }

    void contact_frame(HANDLE device, const cad::Frame& frame) {
        last_raw_frame_ = frame.microseconds;
        if (sample_device_ || pointer_drives_motion_) {
            return;
        }
        if (device != raw_device_) {
            cancel_motion();
            raw_device_ = device;
        }
        std::size_t down{};
        for (std::size_t i = 0; i < frame.count; ++i) {
            down += frame.contacts[i].down;
        }
        if (exact_view_ && down && !sequence_.raw_contacts && !sequence_.raw_owned && !owned_) {
            // First contact cancels coasting before Windows recognizes a gesture.
            cancel_motion();
        }
        if (sequence_.can_claim_raw(down, exact_view_, owned_)) {
            POINT cursor{};
            sequence_.raw_owned = GetCursorPos(&cursor) && in_view(cursor, true);
            if (sequence_.raw_owned) {
                first_orbit_pending_ = true;
                ++counters_.raw_gestures;
                anchor_ = cursor;
                backend_.anchor(cursor, area_);
            }
        }
        sequence_.raw_contacts = down;
        if (!sequence_.raw_owned) {
            if (down) {
                engine_.cancel();
            }
            return;
        }
        if (exact_view_ && !owned_ && down == 2) {
            return;
        }
        if (!gesture_still_active()) {
            cancel_motion();
            return;
        }
        ++counters_.raw_frames;
        counters_.shift_frames += frame.shift;
        last_input_ = frame.microseconds;
        sync_shift(frame.shift);
        if (down != 2) {
            backend_.finish();
        }
        output(engine_.update(frame), frame.microseconds);
        if (down == 0) {
            sequence_.raw_owned = false;
        }
        ensure_timer();
    }

    void ensure_timer() {
        if (!ticking_) {
            // Camera-only gestures use this timer as a watchdog when inertia is off.
            ticking_ = SetTimer(window_, tick_id, camera_without_inertia_ ? 50 : 10, nullptr) != 0;
        }
    }

    static LRESULT CALLBACK observe_queue(int code, WPARAM wp, LPARAM lp) {
        if (code == HC_ACTION && wp == PM_REMOVE && listener_) {
            auto& event = *reinterpret_cast<MSG*>(lp);
            const bool pointer = event.message == WM_POINTERDOWN || event.message == WM_POINTERUPDATE ||
                event.message == WM_POINTERUP;
            const bool ours = event.hwnd == listener_->window_ &&
                (event.message == WM_HOTKEY || event.message == WM_TIMER);
            if (!pointer && !ours) {
                return CallNextHookEx(nullptr, code, wp, lp);
            }
            const auto receiver = listener_->weak_from_this().lock();
            if (!receiver) {
                return CallNextHookEx(nullptr, code, wp, lp);
            }
            if (pointer && GetAncestor(event.hwnd, GA_ROOT) == receiver->window_ &&
                (!receiver->exact_view_ || receiver->viewport_window(event.hwnd) ||
                 IsChild(event.hwnd, receiver->canvas_))) {
                ++receiver->counters_.queued_pointers;
                receiver->observe_target(event.hwnd);
            } else if (ours && receiver->handle(event.message, event.wParam)) {
                event.message = WM_NULL;
                event.wParam = 0;
                event.lParam = 0;
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static LRESULT CALLBACK dispatch(HWND window, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
        // Fusion can process a tab-change event while refreshing the viewport.
        const auto keep_alive = reinterpret_cast<Receiver*>(data)->weak_from_this().lock();
        if (!keep_alive) {
            return DefSubclassProc(window, message, wp, lp);
        }
        auto& receiver = *keep_alive;
        if (window != receiver.window_) {
            if (message == WM_NCDESTROY) {
                auto target = std::find(receiver.targets_.begin(), receiver.targets_.end(), window);
                if (target != receiver.targets_.end()) {
                    *target = nullptr;
                }
                RemoveWindowSubclass(window, dispatch, subclass_id);
                receiver.cancel_motion();
                if (!receiver.exact_view_ && window == receiver.canvas_) {
                    receiver.update_fusion_geometry();
                }
            }
            if (message == WM_SIZE || message == WM_MOVE || message == WM_DPICHANGED || message == WM_NCDESTROY ||
                message == WM_TIMER || message == WM_HOTKEY) {
                return DefSubclassProc(window, message, wp, lp);
            }
        }
        if (message == WM_KILLFOCUS && receiver.owns_focus(reinterpret_cast<HWND>(wp))) {
            // Focus can move between the canvas and a feature's tool window.
            return DefSubclassProc(window, message, wp, lp);
        }
        if (!receiver.backend_.emitting() && receiver.handle(message, wp)) {
            return 0;
        }
        return DefSubclassProc(window, message, wp, lp);
    }

    void update_fusion_geometry() {
        if (exact_view_ || !IsWindow(window_)) {
            return;
        }
        RECT area{};
        POINT center{};
        if (!compute_fusion_area(window_, area, center)) {
            return;
        }
        area_ = area;
        const HWND next_canvas = fusion_canvas_at(window_, center);
        if (next_canvas && GetWindowThreadProcessId(next_canvas, nullptr) == GetCurrentThreadId()) {
            canvas_ = next_canvas;
        }
        ++health_.geometry_updates;
    }

    void observe_target(HWND hwnd) {
        if (hwnd == window_ || !IsWindow(hwnd)) {
            return;
        }
        // Evict destroyed child HWNDs so long sessions with frequent command
        // or widget churn cannot exhaust the fixed subclass slot table.
        for (auto& slot : targets_) {
            if (slot && !IsWindow(slot)) {
                slot = nullptr;
                ++health_.pruned_targets;
            }
        }
        if (std::find(targets_.begin(), targets_.end(), hwnd) != targets_.end()) {
            return;
        }
        const auto free = std::find(targets_.begin(), targets_.end(), nullptr);
        if (free != targets_.end() && GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId() &&
            SetWindowSubclass(hwnd, dispatch, subclass_id, reinterpret_cast<DWORD_PTR>(this))) {
            *free = hwnd;
        }
    }

    void prune_held_pointers() {
        std::size_t write = 0;
        for (std::size_t i = 0; i < held_count_; ++i) {
            POINTER_INFO pi{};
            const bool alive = GetPointerInfo(held_[i], &pi) &&
                (pi.pointerFlags & POINTER_FLAG_INCONTACT) != 0 &&
                (pi.pointerFlags & POINTER_FLAG_CANCELED) == 0;
            if (alive) {
                held_[write++] = held_[i];
            } else {
                ++health_.pruned_held_pointers;
            }
        }
        held_count_ = write;
        if (held_count_ == 0) {
            owned_ = false;
            pointer_drives_motion_ = false;
        }
    }

    bool owns_focus(HWND window) const {
        return window && (window == window_ ||
            (GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId() &&
             GetAncestor(window, GA_ROOTOWNER) == window_));
    }

    bool viewport_window(HWND hit) const {
        return hit && (hit == canvas_ || IsChild(canvas_, hit));
    }

    bool in_view(POINT screen, bool check_start = false) {
        if (!(exact_view_ ? viewport_window(WindowFromPoint(screen)) : PtInRect(&area_, screen))) {
            counters_.out_of_bounds += check_start;
            return false;
        }
        const auto foreground = GetForegroundWindow();
        // A Fusion-owned feature palette can have focus while the enabled
        // design canvas remains interactive. The hit must still be in the
        // design window itself, so the palette keeps its own scroll input.
        if (!owns_focus(foreground) || (!exact_view_ && GetAncestor(WindowFromPoint(screen), GA_ROOT) != window_)) {
            counters_.other_window += check_start;
            return false;
        }
        GUITHREADINFO context{};
        context.cbSize = sizeof(context);
        const bool allowed = IsWindowEnabled(window_) && (!exact_view_ || IsWindowEnabled(canvas_)) &&
            GetGUIThreadInfo(GetCurrentThreadId(), &context) &&
            !(context.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) &&
            !(GetAsyncKeyState(VK_LBUTTON) & 0x8000) && !(GetAsyncKeyState(VK_RBUTTON) & 0x8000) &&
            (!check_start || (!(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)));
        counters_.modal_or_mouse += check_start && !allowed;
        return allowed;
    }

    bool gesture_still_active() {
        // The camera path rechecks the full hit test just before applying motion.
        // Avoid calling WindowFromPoint and querying GUI state for every HID sample.
        return camera_ ? owns_focus(GetForegroundWindow()) : in_view(anchor_);
    }

    bool pointer(UINT message, UINT32 id) {
        POINTER_INFO info{};
        if (!GetPointerInfo(id, &info) || info.pointerType != touchpad) {
            return false;
        }
        ++counters_.pointer_messages;
        counters_.down_messages += message == WM_POINTERDOWN;
        if (message == WM_POINTERDOWN) {
            if (restart_pointer_on_down_) {
                held_count_ = 0;
                restart_pointer_on_down_ = false;
            } else if (held_count_ > 0) {
                prune_held_pointers();
            }
        }
        if (message == WM_POINTERDOWN && held_count_ == 0) {
            POINT cursor{};
            owned_ = GetCursorPos(&cursor) && in_view(cursor, true);
            sequence_.cancelled = false;
            if (owned_) {
                const auto current = now();
                const bool recent_raw = last_raw_frame_ && current >= last_raw_frame_ &&
                    current - last_raw_frame_ < 100'000;
                if (counters_.raw_available && !recent_raw && !sample_device_) {
                    ++health_.raw_pointer_fallbacks;
                    if (!raw_registration_is_current()) {
                        ++health_.raw_registration_lost;
                    }
                }
                pointer_drives_motion_ = !counters_.raw_available || !recent_raw || sample_device_;
                if (pointer_drives_motion_) {
                    cancel_motion();
                    sequence_.cancelled = false;
                    first_orbit_pending_ = true;
                    anchor_ = cursor;
                    backend_.anchor(cursor, area_);
                }
                ++counters_.claimed_gestures;
                last_frame_.reset();
            }
        }
        if (message == WM_POINTERDOWN &&
            std::find(held_.begin(), held_.begin() + held_count_, id) == held_.begin() + held_count_ &&
            held_count_ < held_.size()) {
            held_[held_count_++] = id;
        }
        const bool consume = owned_;
        if (consume && pointer_drives_motion_ && !sequence_.cancelled) {
            if (!gesture_still_active()) {
                ++counters_.interrupted_streams;
                cancel_motion();
            } else if (message != WM_POINTERDOWN) {
                // Windows can synthesize an early DOWN frame during gesture recognition.
                // The first real update establishes the engine's position baseline.
                feed(id, info);
            }
        }
        if (message == WM_POINTERUP || (info.pointerFlags & POINTER_FLAG_CANCELED) != 0) {
            const auto end = held_.begin() + held_count_;
            const auto found = std::find(held_.begin(), end, id);
            if (found != end) {
                *found = held_[--held_count_];
            }
            if (held_count_ == 0) {
                owned_ = false;
                if (pointer_drives_motion_ && !sequence_.cancelled) {
                    backend_.finish();
                    cad::Frame release;
                    release.microseconds = now();
                    engine_.update(release);
                }
                pointer_drives_motion_ = false;
            }
        }
        return consume;
    }

    std::uint64_t pointer_time(const POINTER_INFO& info, std::uint64_t received) const {
        if (info.PerformanceCount && qpc_frequency_.QuadPart > 0) {
            LARGE_INTEGER current;
            QueryPerformanceCounter(&current);
            const auto ticks = current.QuadPart - static_cast<LONGLONG>(info.PerformanceCount);
            const double age = std::max(0.0, static_cast<double>(ticks) * 1e6 / qpc_frequency_.QuadPart);
            return received - static_cast<std::uint64_t>(std::min(age, static_cast<double>(received)));
        }
        const auto event = info.dwTime ? info.dwTime : static_cast<DWORD>(GetMessageTime());
        return cad::pointer_sample_from_ticks(event, GetTickCount64(), tick_origin_, time_origin_, received);
    }

    void feed(UINT32 id, const POINTER_INFO& info) {
        if (last_frame_ == info.frameId && last_device_ == info.sourceDevice) {
            return;
        }
        if (last_frame_ && last_device_ != info.sourceDevice) {
            cancel_motion();
            return;
        }
        const auto received = now();
        const auto sampled = pointer_time(info, received);
        last_frame_ = info.frameId;
        last_device_ = info.sourceDevice;
        if (received - sampled > cad::stale_input_us) {
            ++counters_.stale_input_frames;
            reset_motion();
            recheck_pointer_ = true;
            return;
        }
        if (recheck_pointer_) {
            recheck_pointer_ = false;
            POINT cursor{};
            if (!GetCursorPos(&cursor) || !in_view(cursor, true)) {
                cancel_motion();
                return;
            }
        }
        std::array<POINTER_TOUCH_INFO, 32> points{};
        UINT32 count = static_cast<UINT32>(points.size());
        if (!get_frame_(id, &count, points.data()) || count > points.size()) {
            ++counters_.frame_query_failures;
            counters_.frame_query_error = GetLastError();
            cancel_motion();
            return;
        }
        ++counters_.accepted_frames;
        cad::Frame frame;
        frame.microseconds = sampled;
        frame.shift = navigation_shift();
        frame.count = count;
        std::size_t down{};
        for (std::size_t i = 0; i < frame.count; ++i) {
            const auto& p = points[i].pointerInfo;
            const bool contact = (p.pointerFlags & POINTER_FLAG_INCONTACT) != 0;
            down += contact;
            frame.contacts[i] = {p.pointerId, p.ptHimetricLocationRaw.x / 10'000.0,
                p.ptHimetricLocationRaw.y / 10'000.0, contact, (p.pointerFlags & POINTER_FLAG_CANCELED) == 0};
        }
        last_input_ = frame.microseconds;
        sync_shift(frame.shift);
        if (down != 2) {
            backend_.finish();
        }
        output(engine_.update(frame), sampled);
        ensure_timer();
    }

    void sync_shift(bool shift) {
        if (shift == last_shift_) {
            return;
        }
        last_shift_ = shift;
        first_orbit_pending_ = true;
        // A posted delivery can outlive the contact frame that queued it.
        // Drop the old mode's motion before the camera sees the new mode.
        pending_motion_.clear();
        backend_.cancel();
        engine_.cancel();
    }

    void output(const cad::Navigation& motion, std::uint64_t sampled = 0) {
        if (!camera_) {
            backend_.apply(motion);
            return;
        }
        if (motion.translation.x != 0 || motion.translation.y != 0 || motion.log_zoom != 0) {
            const auto time = now();
            drop_stale_camera_motion(time);
            pending_motion_.add(motion, sampled ? sampled : time);
            queue_camera();
        }
    }

    void drop_stale_camera_motion(std::uint64_t time) {
        if (pending_motion_.expired(time)) {
            ++counters_.stale_camera_batches;
            pending_motion_.clear();
        }
    }

    void queue_camera() {
        const auto time = now();
        // Self-heal if a posted message or waitable timer callback was dropped
        // during a heavy UI stall so camera delivery never permanently jams.
        if (post_pending_ && time >= posted_at_ && time - posted_at_ > 500'000) {
            post_pending_ = false;
            ++health_.recovered_stalls;
        }
        if (deadline_armed_ && time >= deadline_at_ + 250'000) {
            deadline_armed_ = false;
            ++health_.recovered_stalls;
        }
        if (!subclassed_ || post_pending_ || delivery_active_ || pending_motion_.empty()) {
            return;
        }
        if (time < next_delivery_) {
            if (deadline_armed_ || delivery_timer_) {
                return;
            }
            deadline_armed_ = camera_wakeup_.arm(next_delivery_ - time);
            if (deadline_armed_) {
                deadline_at_ = next_delivery_;
                return;
            }
            const auto delay = static_cast<UINT>((next_delivery_ - time + 999) / 1000);
            delivery_timer_ = SetTimer(window_, delivery_tick_id, delay, nullptr) != 0;
            if (delivery_timer_) {
                return;
            }
        }
        // A new HID frame may make delivery due before the Windows timer fires.
        if (delivery_timer_) {
            KillTimer(window_, delivery_tick_id);
            delivery_timer_ = false;
        }
        post_pending_ = PostMessageW(window_, motion_message_, reinterpret_cast<WPARAM>(this), 0) != 0;
        if (post_pending_) {
            posted_at_ = time;
        }
    }

    void flush_camera() {
        sync_shift(navigation_shift());
        drop_stale_camera_motion(now());
        if (!camera_ || pending_motion_.empty()) {
            return;
        }
        const auto started = pending_motion_.started();
        const auto motion = pending_motion_.take();
        delivery_active_ = true;
        camera_command(motion.drag, motion.translation, motion.log_zoom, started);
        delivery_active_ = false;
        queue_camera();
    }

    void camera_command(cad::Drag drag, cad::Vector motion, double zoom, std::uint64_t batch_started) {
        if (!exact_view_ && !IsWindow(canvas_)) {
            update_fusion_geometry();
        }
        const auto start = now();
        const bool first_orbit = drag == cad::Drag::orbit && std::exchange(first_orbit_pending_, false);
        const auto command_boundary = counters_.command_boundaries;
        const bool owned_tool = diagnostics_ && GetForegroundWindow() != window_;
        const bool applied = camera_(static_cast<int>(drag), motion.x, motion.y, zoom, canvas_, anchor_.x, anchor_.y);
        const auto finished = now();
        const auto elapsed = finished - start;
        if (counters_.camera_updates == 0 && counters_.camera_failures == 0) {
            counters_.first_camera_microseconds = elapsed;
        }
        counters_.camera_peak_microseconds = std::max(counters_.camera_peak_microseconds, elapsed);
        counters_.camera_total_microseconds += elapsed;
        counters_.camera_updates_over_17ms += elapsed >= 16'667;
        counters_.camera_updates_over_33ms += elapsed >= 33'333;
        if (applied) {
            if (diagnostics_) {
                latency_.record(finished - batch_started);
                if (first_orbit) orbit_latency_.record(finished - batch_started);
            }
            if (command_boundary == counters_.command_boundaries) {
                if (awaiting_command_camera_) {
                    auto& peak = counters_.first_camera_after_command_peak_microseconds;
                    peak = std::max(peak, elapsed);
                    awaiting_command_camera_ = false;
                }
                camera_cost_ = cad::update_camera_cost(camera_cost_, elapsed);
                next_delivery_ = cad::camera_deadline(finished, elapsed, camera_cost_);
            }
            ++counters_.camera_updates;
            counters_.owned_foreground_updates += owned_tool;
            counters_.pan_updates += drag == cad::Drag::pan && (motion.x != 0 || motion.y != 0);
            counters_.orbit_updates += drag == cad::Drag::orbit && (motion.x != 0 || motion.y != 0);
            counters_.zoom_updates += zoom != 0;
        } else {
            ++counters_.camera_failures;
            restart_pointer_on_down_ = true;
            cancel_motion();
        }
    }

    bool navigation_shift() const {
        return sample_device_ ? sample_ == Sample::orbit : shift_held();
    }

    void start_sample(Sample sample) {
        POINT cursor{};
        if (sample_device_ || !GetCursorPos(&cursor) || !in_view(cursor)) {
            counters_.synthetic_error = ERROR_INVALID_WINDOW_HANDLE;
            return;
        }
        constexpr SyntheticParams params{touchpad, 2, POINTER_FEEDBACK_NONE, nullptr, 10'000, 6'000, 3};
        const auto create = user32<CreateTouchpad>("CreateSyntheticPointerDevice2", 0);
        sample_device_ = create ? create(&params) : nullptr;
        if (!sample_device_) {
            counters_.synthetic_error = create ? GetLastError() : ERROR_PROC_NOT_FOUND;
            return;
        }
        sample_ = sample;
        sample_phase_ = -8;  // Let the test shortcut's modifiers return to their up state.
        if (!SetTimer(window_, sample_tick_id, 12, nullptr)) {
            counters_.synthetic_error = GetLastError();
            stop_sample();
        }
    }

    void sample_frame() {
        POINT cursor{};
        if (!sample_device_ || !GetCursorPos(&cursor) || !in_view(cursor)) {
            stop_sample();
            return;
        }
        const auto step = sample_phase_++;
        constexpr int last = 24;
        if (step < 0) {
            return;
        }
        if (step > last) {
            // Leave the device alive long enough to deliver the lift and
            // present the tail of the final coalesced update.
            if (step == last + 5) {
                stop_sample();
            }
            return;
        }
        std::array<POINTER_TYPE_INFO, 2> points{};
        for (std::size_t i = 0; i < points.size(); ++i) {
            auto& point = points[i];
            point.type = touchpad;
            auto& info = point.touchInfo.pointerInfo;
            info.pointerType = touchpad;
            info.pointerId = static_cast<UINT32>(i);
            info.pointerFlags = POINTER_FLAG_CONFIDENCE;
            if (step < last) {
                info.pointerFlags |= POINTER_FLAG_INCONTACT | POINTER_FLAG_INRANGE;
            }
            if (sample_ == Sample::pinch) {
                info.ptHimetricLocation = {5'000 + (i == 0 ? -1 : 1) * (1'100 + 32 * step), 2'800};
            } else {
                info.ptHimetricLocation = {2'500 + static_cast<LONG>(i) * 2'200 + 65 * step,
                                           1'400 + 70 * step};
            }
        }
        if (InjectSyntheticPointerInput(sample_device_, points.data(), static_cast<UINT32>(points.size()))) {
            ++counters_.synthetic_frames;
        } else {
            counters_.synthetic_error = GetLastError();
            stop_sample();
        }
    }

    void stop_sample() {
        if (sample_device_) {
            KillTimer(window_, sample_tick_id);
            DestroySyntheticPointerDevice(sample_device_);
            sample_device_ = nullptr;
        }
    }

    void cancel_motion() {
        sequence_.cancel();
        reset_motion();
    }

    // A timing discontinuity discards deltas but preserves pointer ownership
    // and any existing hard cancellation (focus, mouse, or command change).
    void reset_motion() {
        deadline_armed_ = false;
        if (ticking_) {
            KillTimer(window_, tick_id);
            ticking_ = false;
        }
        if (delivery_timer_) {
            KillTimer(window_, delivery_tick_id);
            delivery_timer_ = false;
        }
        engine_.cancel();
        backend_.cancel();
        pending_motion_.clear();
        sequence_.raw_owned = false;
    }

    bool handle(UINT message, WPARAM wp) {
        if (wake_message_ && message == wake_message_ && wp == reinterpret_cast<WPARAM>(this)) {
            deadline_armed_ = false;
            if (!post_pending_ && !delivery_active_ && !pending_motion_.empty()) {
                // A cancelled arm can have a wake already in the UI queue.
                if (now() < next_delivery_) {
                    queue_camera();
                } else {
                    deliver_in_view();
                }
            }
            return true;
        }
        if (message == motion_message_ && wp == reinterpret_cast<WPARAM>(this)) {
            post_pending_ = false;
            counters_.camera_queue_peak_microseconds = std::max(
                counters_.camera_queue_peak_microseconds, now() - posted_at_);
            deliver_in_view();
            return true;
        }
        switch (message) {
        case WM_POINTERDOWN:
        case WM_POINTERUPDATE:
        case WM_POINTERUP:
            return pointer(message, GET_POINTERID_WPARAM(wp));
        case WM_TIMER:
            if (wp == delivery_tick_id) {
                if (delivery_timer_) {
                    KillTimer(window_, delivery_tick_id);
                    delivery_timer_ = false;
                    queue_camera();
                }
                return true;
            }
            if (wp == sample_tick_id) {
                sample_frame();
                return true;
            }
            if (wp == tick_id) {
                if (!ticking_) {
                    return true;
                }
                POINT cursor{};
                const auto time = now();
                const bool contact_active = sequence_.raw_owned || (pointer_drives_motion_ && held_count_ != 0);
                if (!GetCursorPos(&cursor) || !in_view(cursor) ||
                    (!contact_active && time - last_input_ > 2'000'000)) {
                    cancel_motion();
                } else if (contact_active && time - last_input_ > 150'000) {
                    reset_motion();
                    sequence_.raw_contacts = 0;
                    recheck_pointer_ = pointer_drives_motion_;
                } else if (!contact_active) {
                    sync_shift(navigation_shift());
                    const auto motion = engine_.advance(time);
                    if (motion.inertial) {
                        output(motion);
                    } else if (!post_pending_ && !delivery_timer_ && !deadline_armed_) {
                        cancel_motion();
                    }
                }
                return true;
            }
            break;
        case WM_HOTKEY:
            if (wp == sample_id || wp == pinch_sample_id) {
                start_sample(wp == pinch_sample_id ? Sample::pinch : Sample::pan);
                return true;
            }
            if (wp == orbit_sample_id) {
                start_sample(Sample::orbit);
                return true;
            }
            if (wp == emergency_id) {
                navigation_suspended = true;
                detach();
                return true;
            }
            break;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_XBUTTONDOWN:
        case WM_KILLFOCUS:
        case WM_CANCELMODE:
            restart_pointer_on_down_ = true;
            cancel_motion();
            break;
        case WM_ACTIVATEAPP:
            if (!wp) {
                stop_sample();
                cancel_motion();
                restart_pointer_on_down_ = true;
            }
            break;
        case WM_POINTERCAPTURECHANGED: {
            const auto end = held_.begin() + held_count_;
            if (std::find(held_.begin(), end, GET_POINTERID_WPARAM(wp)) != end) {
                if (pointer_drives_motion_ || exact_view_) {
                    cancel_motion();
                }
                held_count_ = 0;
                owned_ = false;
                pointer_drives_motion_ = false;
            }
            break;
        }
        case WM_SIZE:
        case WM_MOVE:
        case WM_DPICHANGED:
            cancel_motion();
            if (!exact_view_) {
                update_fusion_geometry();
            }
            break;
        case WM_NCDESTROY:
            detach();
            break;
        }
        return false;
    }

    void deliver_in_view() {
        POINT cursor{};
        if (GetCursorPos(&cursor) && in_view(cursor)) {
            flush_camera();
        } else {
            cancel_motion();
        }
    }

    HWND window_;
    HWND canvas_;
    RECT area_;
    RegisterThread register_thread_{user32<RegisterThread>("RegisterTouchpadCapableThread", 2688)};
    GetTouchpadFrame get_frame_{user32<GetTouchpadFrame>("GetPointerFrameTouchpadInfo", 2693)};
    FusionMouse backend_;
    cad::GestureEngine engine_;
    std::array<UINT32, 16> held_{};
    std::array<HWND, 16> targets_{};
    std::size_t held_count_{};
    std::optional<UINT32> last_frame_;
    HANDLE last_device_{};
    const std::uint64_t tick_origin_{GetTickCount64()};
    const std::uint64_t time_origin_{now()};
    const LARGE_INTEGER qpc_frequency_{[] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f; }()};
    bool recheck_pointer_{};
    std::uint64_t last_input_{};
    std::uint64_t last_raw_frame_{};
    bool last_shift_{};
    bool owned_{};
    bool pointer_drives_motion_{};
    bool restart_pointer_on_down_{};
    cad::InputSequence sequence_;
    bool ticking_{};
    bool hotkey_{};
    bool subclassed_{};
    bool registered_{};
    bool diagnostics_{};
    bool sample_hotkey_{};
    bool pinch_sample_hotkey_{};
    bool orbit_sample_hotkey_{};
    Sample sample_{};
    HSYNTHETICPOINTERDEVICE sample_device_{};
    int sample_phase_{};
    inline static Receiver* listener_{};
    HHOOK queue_hook_{};
    CameraUpdate camera_{};
    bool camera_without_inertia_{};
    bool exact_view_{};
    POINT anchor_{};
    cad::CameraMotion pending_motion_;
    cad::RawTouchpad raw_;
    HWND raw_window_{};
    HANDLE raw_device_{};
    bool raw_class_registered_{};
    bool discarding_stale_input_{};
    UINT motion_message_{};
    std::uint64_t posted_at_{};
    std::uint64_t deadline_at_{};
    std::uint64_t next_delivery_{};
    std::uint64_t camera_cost_{cad::initial_camera_cost};
    bool awaiting_command_camera_{};
    bool post_pending_{};
    bool delivery_timer_{};
    bool deadline_armed_{};
    UINT wake_message_{};
    cad::CameraWakeup camera_wakeup_;
    cad::BatchLatency latency_;
    cad::BatchLatency orbit_latency_;
    bool first_orbit_pending_{true};
    bool delivery_active_{};
    Counters counters_;
    HealthCounters health_;
};

// Fusion's stop handler owns cleanup. Avoid User32 calls under the DLL loader
// lock during process teardown.
std::shared_ptr<Receiver>* receiver{};

void clear_receiver() {
    const std::unique_ptr<std::shared_ptr<Receiver>> previous(std::exchange(receiver, nullptr));
    if (previous) {
        (*previous)->detach();
    }
}

DWORD attach_receiver(HWND root, HWND canvas, RECT area, const Profile& profile, CameraUpdate camera,
                      bool exact_view = false) {
    try {
        clear_receiver();
        auto candidate = std::make_unique<std::shared_ptr<Receiver>>(
            std::make_shared<Receiver>(root, canvas, area, profile, camera, exact_view));
        const DWORD result = (*candidate)->attach();
        if (result == ERROR_SUCCESS) {
            receiver = candidate.release();
        }
        return result;
    } catch (...) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}

}  // namespace

extern "C" __declspec(dllexport) DWORD cad_attach(const Profile* profile, CameraUpdate camera) noexcept {
    if (navigation_suspended) {
        return ERROR_CANCELLED;
    }
    if (!profile ||
        !(profile->pan_pixels > 0 && profile->pan_pixels <= 5'000) ||
        !(profile->orbit_pixels > 0 && profile->orbit_pixels <= 5'000) ||
        !(std::abs(profile->wheel_detents) > 0 && std::abs(profile->wheel_detents) <= 100) ||
        !(profile->smoothing >= 0 && profile->smoothing <= 100) ||
        profile->arbitration < 0 || profile->arbitration > 2 ||
        profile->inertia_mask < 0 || profile->inertia_mask > 7) {
        return ERROR_INVALID_PARAMETER;
    }
    const auto thread = GetCurrentThreadId();
    HWND source = GetActiveWindow();
    if (!source) {
        const HWND foreground = GetForegroundWindow();
        if (foreground && GetWindowThreadProcessId(foreground, nullptr) == thread) {
            source = foreground;
        }
    }
    const HWND window = source ? GetAncestor(source, GA_ROOTOWNER) : nullptr;
    RECT area{};
    POINT center{};
    if (!window || GetWindowThreadProcessId(window, nullptr) != thread ||
        !compute_fusion_area(window, area, center)) {
        return ERROR_INVALID_WINDOW_HANDLE;
    }
    const HWND canvas = fusion_canvas_at(window, center);
    if (!canvas || GetWindowThreadProcessId(canvas, nullptr) != thread) {
        return ERROR_INVALID_WINDOW_HANDLE;
    }
    return attach_receiver(window, canvas, area, *profile, camera);
}

extern "C" __declspec(dllexport) DWORD cad_attach_viewport(HWND canvas, DWORD inertia_mask, BOOL diagnostics,
                                                         CameraUpdate camera) noexcept {
    if (navigation_suspended) {
        return ERROR_CANCELLED;
    }
    if (!camera || inertia_mask > 7) {
        return ERROR_INVALID_PARAMETER;
    }
    const HWND root = GetAncestor(canvas, GA_ROOT);
    const auto thread = GetCurrentThreadId();
    if (!root || root == canvas || GetWindowThreadProcessId(canvas, nullptr) != thread ||
        GetWindowThreadProcessId(root, nullptr) != thread) {
        return ERROR_INVALID_WINDOW_HANDLE;
    }
    const Profile profile{1, 1, 1, 14, static_cast<int>(cad::Arbitration::adaptive),
                          static_cast<int>(inertia_mask), diagnostics};
    return attach_receiver(root, canvas, {}, profile, camera, true);
}

extern "C" __declspec(dllexport) void cad_reset_viewport_suspend() noexcept {
    navigation_suspended = false;
}

extern "C" __declspec(dllexport) BOOL cad_navigation_suspended() noexcept {
    return navigation_suspended;
}

extern "C" __declspec(dllexport) void cad_detach() noexcept {
    clear_receiver();
}

extern "C" __declspec(dllexport) BOOL cad_active() noexcept {
    return receiver && (*receiver)->active();
}

extern "C" __declspec(dllexport) std::uint64_t cad_viewport_gesture_id() noexcept {
    return receiver ? (*receiver)->gesture_id() : 0;
}

extern "C" __declspec(dllexport) BOOL cad_set_viewport_curves(const cad::SpeedCurve* pan,
                                                             const cad::SpeedCurve* zoom) noexcept {
    const auto valid = [](const cad::SpeedCurve* curve) {
        return curve && (curve->style == cad::Curve::linear ||
            (curve->style >= cad::Curve::natural && curve->style <= cad::Curve::motivity)) &&
            curve->midpoint >= 0.05 && curve->midpoint <= 30 &&
            curve->growth >= 0.1 && curve->growth <= 5 && curve->limit >= 1 && curve->limit <= 5;
    };
    if (!receiver || !valid(pan) || !valid(zoom)) {
        return FALSE;
    }
    const auto active = *receiver;
    active->set_speed_curves(*pan, *zoom);
    return TRUE;
}

extern "C" __declspec(dllexport) void cad_command_boundary() noexcept {
    if (receiver) {
        // Cancelling the native backend can synchronously dispatch a window
        // message, so retain the receiver for the whole transition.
        const auto active = *receiver;
        active->command_boundary();
    }
}

extern "C" __declspec(dllexport) void cad_counters(Counters* counters) noexcept {
    if (counters) {
        *counters = receiver ? (*receiver)->counters() : Counters{};
    }
}

struct NavigationStats {
    std::uint64_t raw_frames, pointer_frames, claimed, updates, failures, pan, orbit, zoom;
    std::uint64_t peak_camera_us, stale_input, stale_motion;
};

extern "C" __declspec(dllexport) void cad_navigation_stats(NavigationStats* stats) noexcept {
    if (stats) {
        const auto counts = receiver ? (*receiver)->counters() : Counters{};
        *stats = {counts.raw_frames, counts.accepted_frames, counts.claimed_gestures, counts.camera_updates,
                  counts.camera_failures, counts.pan_updates, counts.orbit_updates, counts.zoom_updates,
                  counts.camera_peak_microseconds, counts.stale_input_frames, counts.stale_camera_batches};
    }
}

// Separate export preserves both existing diagnostic structure layouts.
extern "C" __declspec(dllexport) void cad_batch_latency(BOOL first_orbit, std::uint64_t* p95, std::uint64_t* peak) noexcept {
    if (p95 && peak) {
        *p95 = receiver ? (*receiver)->latency(first_orbit != FALSE).p95() : 0;
        *peak = receiver ? (*receiver)->latency(first_orbit != FALSE).peak() : 0;
    }
}

extern "C" __declspec(dllexport) void cad_health_counters(HealthCounters* counters) noexcept {
    if (counters) {
        *counters = receiver ? (*receiver)->health() : HealthCounters{};
    }
}
