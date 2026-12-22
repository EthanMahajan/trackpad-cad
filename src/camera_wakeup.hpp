#pragma once

#include <windows.h>
#include <cstdint>

namespace cad {

// Only the posted message runs camera work. The pool callback never calls
// into CAD or waits for the UI, including during add-in teardown.
class CameraWakeup {
public:
    CameraWakeup() = default;
    CameraWakeup(const CameraWakeup&) = delete;
    CameraWakeup& operator=(const CameraWakeup&) = delete;
    ~CameraWakeup() { close(); }

    void open(HWND window, UINT message, WPARAM cookie) {
        window_ = window;
        message_ = message;
        cookie_ = cookie;
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (timer_) {
            wait_ = CreateThreadpoolWait(wake, this, nullptr);
        }
    }

    bool arm(std::uint64_t delay_us) {
        if (!wait_) {
            return false;
        }
        const auto bounded_us = (delay_us < 1 ? 1 : (delay_us > 1'000'000 ? 1'000'000 : delay_us));
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(bounded_us * 10);
        if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
            return false;
        }
        SetThreadpoolWait(wait_, timer_, nullptr);
        return true;
    }

    void close() {
        if (wait_) {
            SetThreadpoolWait(wait_, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(wait_, TRUE);
            CloseThreadpoolWait(wait_);
            wait_ = nullptr;
        }
        if (timer_) {
            CloseHandle(timer_);
            timer_ = nullptr;
        }
    }

private:
    static void CALLBACK wake(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) {
        const auto& self = *static_cast<CameraWakeup*>(context);
        PostMessageW(self.window_, self.message_, self.cookie_, 0);
    }

    HWND window_{};
    UINT message_{};
    WPARAM cookie_{};
    HANDLE timer_{};
    PTP_WAIT wait_{};
};

}  // namespace cad
