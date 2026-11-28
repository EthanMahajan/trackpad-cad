#include "navigation_backend.hpp"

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
constexpr int emergency_id = 0x5443;
constexpr int sample_id = 0x5444;
constexpr auto touchpad = static_cast<POINTER_INPUT_TYPE>(5);
using Clock = std::chrono::steady_clock;
using RegisterThread = BOOL (WINAPI*)(BOOL);
using GetTouchpadFrame = BOOL (WINAPI*)(UINT32, UINT32*, POINTER_TOUCH_INFO*);
using CameraUpdate = BOOL (*)(int, double, double, double, LONG, LONG);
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
};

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
    return config;
}

class Receiver {
public:
    Receiver(HWND root, HWND canvas, RECT screen, Profile profile, CameraUpdate camera)
        : window_(root), area_(screen), backend_(canvas, profile), engine_(settings(profile)),
          diagnostics_(profile.diagnostics != 0), camera_(camera) {}

    ~Receiver() { detach(); }

    DWORD attach() {
        if (!register_thread_ || !get_frame_) {
            return ERROR_PROC_NOT_FOUND;
        }
        if (!SetWindowSubclass(window_, dispatch, subclass_id, reinterpret_cast<DWORD_PTR>(this))) {
            return ERROR_NOT_SUPPORTED;
        }
        subclassed_ = true;
        if (!RegisterHotKey(window_, emergency_id, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_F12)) {
            return GetLastError();
        }
        hotkey_ = true;
        if (diagnostics_) {
            sample_hotkey_ = RegisterHotKey(window_, sample_id, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_F11);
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
        return ERROR_SUCCESS;
    }

    void detach() {
        stop_sample();
        cancel_motion();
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

    HWND window() const { return subclassed_ ? window_ : nullptr; }
    Counters counters() const { return counters_; }

private:
    static LRESULT CALLBACK observe_queue(int code, WPARAM wp, LPARAM lp) {
        if (code == HC_ACTION && wp == PM_REMOVE && listener_) {
            auto& event = *reinterpret_cast<MSG*>(lp);
            const bool pointer = event.message == WM_POINTERDOWN || event.message == WM_POINTERUPDATE ||
                event.message == WM_POINTERUP;
            const bool ours = event.hwnd == listener_->window_ &&
                (event.message == WM_HOTKEY || event.message == WM_TIMER);
            if (pointer && GetAncestor(event.hwnd, GA_ROOT) == listener_->window_) {
                ++listener_->counters_.queued_pointers;
                listener_->observe_target(event.hwnd);
            } else if (ours && listener_->handle(event.message, event.wParam)) {
                event.message = WM_NULL;
                event.wParam = 0;
                event.lParam = 0;
            }
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static LRESULT CALLBACK dispatch(HWND window, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
        auto& receiver = *reinterpret_cast<Receiver*>(data);
        if (window != receiver.window_) {
            if (message == WM_NCDESTROY) {
                auto target = std::find(receiver.targets_.begin(), receiver.targets_.end(), window);
                if (target != receiver.targets_.end()) {
                    *target = nullptr;
                }
                RemoveWindowSubclass(window, dispatch, subclass_id);
                receiver.cancel_motion();
            }
            if (message == WM_SIZE || message == WM_DPICHANGED || message == WM_NCDESTROY ||
                message == WM_TIMER || message == WM_HOTKEY) {
                return DefSubclassProc(window, message, wp, lp);
            }
        }
        if (!receiver.backend_.emitting() && receiver.handle(message, wp)) {
            return 0;
        }
        return DefSubclassProc(window, message, wp, lp);
    }

    void observe_target(HWND hwnd) {
        if (hwnd == window_ || std::find(targets_.begin(), targets_.end(), hwnd) != targets_.end()) {
            return;
        }
        const auto free = std::find(targets_.begin(), targets_.end(), nullptr);
        if (free != targets_.end() && GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId() &&
            SetWindowSubclass(hwnd, dispatch, subclass_id, reinterpret_cast<DWORD_PTR>(this))) {
            *free = hwnd;
        }
    }

    bool in_view(POINT screen, bool check_start = false) {
        if (!PtInRect(&area_, screen)) {
            counters_.out_of_bounds += check_start;
            return false;
        }
        if (GetForegroundWindow() != window_ || GetAncestor(WindowFromPoint(screen), GA_ROOT) != window_) {
            counters_.other_window += check_start;
            return false;
        }
        GUITHREADINFO context{};
        context.cbSize = sizeof(context);
        const bool allowed = IsWindowEnabled(window_) &&
            GetGUIThreadInfo(GetCurrentThreadId(), &context) &&
            !(context.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) &&
            !(GetKeyState(VK_LBUTTON) & 0x8000) && !(GetKeyState(VK_RBUTTON) & 0x8000) &&
            (!check_start || (!(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000)));
        counters_.modal_or_mouse += check_start && !allowed;
        return allowed;
    }

    bool pointer(UINT message, UINT32 id) {
        POINTER_INFO info{};
        if (!GetPointerInfo(id, &info) || info.pointerType != touchpad) {
            return false;
        }
        ++counters_.pointer_messages;
        counters_.down_messages += message == WM_POINTERDOWN;
        if (message == WM_POINTERDOWN && held_count_ == 0) {
            POINT cursor{};
            owned_ = GetCursorPos(&cursor) && in_view(cursor, true);
            cancelled_ = false;
            if (owned_) {
                cancel_motion();
                cancelled_ = false;
                ++counters_.claimed_gestures;
                anchor_ = cursor;
                backend_.anchor(cursor, area_);
                last_frame_.reset();
            }
        }
        if (message == WM_POINTERDOWN &&
            std::find(held_.begin(), held_.begin() + held_count_, id) == held_.begin() + held_count_ &&
            held_count_ < held_.size()) {
            held_[held_count_++] = id;
        }
        const bool consume = owned_;
        if (consume && !cancelled_) {
            if (!in_view(anchor_)) {
                ++counters_.interrupted_streams;
                cancel_motion();
            } else if (message != WM_POINTERDOWN) {
                // Windows can synthesize an early DOWN frame during gesture recognition.
                // The first real update establishes the engine's position baseline.
                feed(id, info);
            }
        }
        if (message == WM_POINTERUP) {
            const auto end = held_.begin() + held_count_;
            const auto found = std::find(held_.begin(), end, id);
            if (found != end) {
                *found = held_[--held_count_];
            }
            if (held_count_ == 0) {
                owned_ = false;
                backend_.finish();
                if (!cancelled_) {
                    cad::Frame release;
                    release.microseconds = now();
                    engine_.update(release);
                }
            }
        }
        return consume;
    }

    void feed(UINT32 id, const POINTER_INFO& info) {
        if (last_frame_ == info.frameId && last_device_ == info.sourceDevice) {
            return;
        }
        if (last_frame_ && last_device_ != info.sourceDevice) {
            cancel_motion();
            return;
        }
        std::array<POINTER_TOUCH_INFO, 32> points{};
        UINT32 count = static_cast<UINT32>(points.size());
        if (!get_frame_(id, &count, points.data()) || count > points.size()) {
            ++counters_.frame_query_failures;
            counters_.frame_query_error = GetLastError();
            cancel_motion();
            return;
        }
        last_frame_ = info.frameId;
        last_device_ = info.sourceDevice;
        ++counters_.accepted_frames;
        cad::Frame frame;
        frame.microseconds = now();
        frame.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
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
        if (down != 2 || frame.shift != last_shift_) {
            backend_.finish();
            last_shift_ = frame.shift;
        }
        output(engine_.update(frame));
        if (!ticking_) {
            ticking_ = SetTimer(window_, tick_id, 9, nullptr) != 0;
        }
    }

    void output(const cad::Navigation& motion) {
        if (!camera_) {
            backend_.apply(motion);
            return;
        }
        if (motion.translation.x != 0 || motion.translation.y != 0) {
            auto& total = motion.drag == cad::Drag::orbit ? pending_orbit_ : pending_pan_;
            total.x += motion.translation.x;
            total.y += motion.translation.y;
        }
        pending_zoom_ += motion.log_zoom;
    }

    void flush_camera() {
        if (!camera_) {
            return;
        }
        const auto pan = std::exchange(pending_pan_, {});
        const auto orbit = std::exchange(pending_orbit_, {});
        const auto zoom = std::exchange(pending_zoom_, 0);
        if (pan.x != 0 || pan.y != 0 || zoom != 0) {
            camera_command(cad::Drag::pan, pan, zoom);
        }
        if (orbit.x != 0 || orbit.y != 0) {
            camera_command(cad::Drag::orbit, orbit, 0);
        }
    }

    void camera_command(cad::Drag drag, cad::Vector motion, double zoom) {
        const auto start = now();
        const bool applied = camera_(static_cast<int>(drag), motion.x, motion.y, zoom, anchor_.x, anchor_.y);
        counters_.camera_peak_microseconds = std::max(counters_.camera_peak_microseconds, now() - start);
        if (applied) {
            ++counters_.camera_updates;
        } else {
            ++counters_.camera_failures;
            cancel_motion();
        }
    }

    void start_sample() {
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
            info.dwTime = static_cast<DWORD>(1 + step * 12);
            info.ptHimetricLocation = {2'500 + static_cast<LONG>(i) * 2'200 + 65 * step,
                                       1'400 + 70 * step};
        }
        if (InjectSyntheticPointerInput(sample_device_, points.data(), static_cast<UINT32>(points.size()))) {
            ++counters_.synthetic_frames;
        } else {
            counters_.synthetic_error = GetLastError();
            stop_sample();
        }
        if (step == last) {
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
        if (ticking_) {
            KillTimer(window_, tick_id);
            ticking_ = false;
        }
        engine_.cancel();
        backend_.cancel();
        pending_pan_ = {};
        pending_orbit_ = {};
        pending_zoom_ = 0;
        cancelled_ = true;
    }

    bool handle(UINT message, WPARAM wp) {
        switch (message) {
        case WM_POINTERDOWN:
        case WM_POINTERUPDATE:
        case WM_POINTERUP:
            return pointer(message, GET_POINTERID_WPARAM(wp));
        case WM_TIMER:
            if (wp == sample_tick_id) {
                sample_frame();
                return true;
            }
            if (wp == tick_id) {
                POINT cursor{};
                const auto time = now();
                if (!GetCursorPos(&cursor) || !in_view(cursor) || time - last_input_ > 2'000'000 ||
                    (held_count_ != 0 && time - last_input_ > 150'000)) {
                    cancel_motion();
                } else if (held_count_ == 0) {
                    const auto motion = engine_.advance(time);
                    if (motion.inertial) {
                        output(motion);
                        flush_camera();
                    } else {
                        flush_camera();
                        cancel_motion();
                    }
                } else {
                    flush_camera();
                }
                return true;
            }
            break;
        case WM_HOTKEY:
            if (wp == sample_id) {
                start_sample();
                return true;
            }
            if (wp == emergency_id) {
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
            cancel_motion();
            break;
        case WM_POINTERCAPTURECHANGED:
            cancel_motion();
            held_count_ = 0;
            owned_ = false;
            break;
        case WM_SIZE:
        case WM_DPICHANGED:
        case WM_NCDESTROY:
            detach();
            break;
        }
        return false;
    }

    HWND window_;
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
    std::uint64_t last_input_{};
    bool last_shift_{};
    bool owned_{};
    bool cancelled_{};
    bool ticking_{};
    bool hotkey_{};
    bool subclassed_{};
    bool registered_{};
    bool diagnostics_{};
    bool sample_hotkey_{};
    HSYNTHETICPOINTERDEVICE sample_device_{};
    int sample_phase_{};
    inline static Receiver* listener_{};
    HHOOK queue_hook_{};
    CameraUpdate camera_{};
    POINT anchor_{};
    cad::Vector pending_pan_{};
    cad::Vector pending_orbit_{};
    double pending_zoom_{};
    Counters counters_;
};

// Fusion's stop handler owns cleanup. Avoid User32 calls under the DLL loader
// lock during process teardown.
Receiver* receiver{};
}  // namespace

extern "C" __declspec(dllexport) DWORD cad_attach(const Profile* profile, CameraUpdate camera) noexcept {
    if (!profile ||
        !(profile->pan_pixels > 0 && profile->pan_pixels <= 5'000) ||
        !(profile->orbit_pixels > 0 && profile->orbit_pixels <= 5'000) ||
        !(std::abs(profile->wheel_detents) > 0 && std::abs(profile->wheel_detents) <= 100) ||
        !(profile->smoothing >= 0 && profile->smoothing <= 100) ||
        profile->arbitration < 0 || profile->arbitration > 2 ||
        profile->inertia_mask < 0 || profile->inertia_mask > 7) {
        return ERROR_INVALID_PARAMETER;
    }
    const HWND window = GetForegroundWindow();
    RECT client{};
    POINT origin{};
    if (!window || GetWindow(window, GW_OWNER) != nullptr ||
        GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId() ||
        !GetClientRect(window, &client) || !ClientToScreen(window, &origin)) {
        return ERROR_INVALID_WINDOW_HANDLE;
    }
    // Fusion's viewport API and Win32 can use different screen units at high
    // DPI. Use Win32 client coordinates for hit testing throughout this bridge.
    const RECT area{origin.x + client.right * 28 / 100, origin.y + client.bottom * 25 / 100,
                    origin.x + client.right * 85 / 100, origin.y + client.bottom * 85 / 100};
    const POINT center{area.left + (area.right - area.left) / 2, area.top + (area.bottom - area.top) / 2};
    const HWND canvas = WindowFromPoint(center);
    if (area.left >= area.right || area.top >= area.bottom || !canvas ||
        GetAncestor(canvas, GA_ROOT) != window ||
        GetWindowThreadProcessId(canvas, nullptr) != GetCurrentThreadId()) {
        return ERROR_INVALID_WINDOW_HANDLE;
    }
    try {
        delete receiver;
        receiver = nullptr;
        auto candidate = std::make_unique<Receiver>(window, canvas, area, *profile, camera);
        const DWORD result = candidate->attach();
        if (result == ERROR_SUCCESS) {
            receiver = candidate.release();
        }
        return result;
    } catch (...) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}

extern "C" __declspec(dllexport) void cad_detach() noexcept {
    delete receiver;
    receiver = nullptr;
}

extern "C" __declspec(dllexport) BOOL cad_active() noexcept {
    return receiver && receiver->window();
}

extern "C" __declspec(dllexport) void cad_counters(Counters* counters) noexcept {
    if (counters) {
        *counters = receiver ? receiver->counters() : Counters{};
    }
}
