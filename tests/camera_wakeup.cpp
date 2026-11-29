#include "camera_wakeup.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>

namespace {
bool receive(HWND window, UINT message, WPARAM cookie) {
    const auto end = GetTickCount64() + 2000;
    for (;;) {
        MSG packet{};
        if (PeekMessageW(&packet, window, message, message, PM_REMOVE)) {
            return packet.wParam == cookie;
        }
        const auto time = GetTickCount64();
        if (time >= end) return false;
        MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(end - time), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}
}

int main() {
    const HWND window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                        nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return 1;
    constexpr UINT wake = WM_APP + 1;
    cad::CameraWakeup timer;
    timer.open(window, wake, 42);
    using Clock = std::chrono::steady_clock;
    for (UINT delay_ms : {2u, 4u, 8u}) {
        std::array<double, 25> old_ms{}, new_ms{};
        // Run each mechanism independently. Alternating them phase-locks
        // the coarse timer to the preceding high-resolution wake.
        for (double& elapsed : old_ms) {
            const auto start = Clock::now();
            if (!SetTimer(window, 11, delay_ms, nullptr) || !receive(window, WM_TIMER, 11)) return 2;
            elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            KillTimer(window, 11);
        }
        for (double& elapsed : new_ms) {
            const auto start = Clock::now();
            if (!timer.arm(delay_ms * 1000) || !receive(window, wake, 42)) return 3;
            elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        }
        std::sort(old_ms.begin(), old_ms.end());
        std::sort(new_ms.begin(), new_ms.end());
        std::cout << delay_ms << " ms requested, median window timer " << old_ms[12]
                  << " ms, median waitable timer " << new_ms[12] << " ms\n";
    }
    if (!timer.arm(500'000)) return 4;
    timer.close();
    if (timer.arm(1000)) return 5;
    DestroyWindow(window);
}
