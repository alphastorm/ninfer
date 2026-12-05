#pragma once

#include <algorithm>
#include <chrono>
#include <utility>

namespace ninfer::runtime {

class IdleWarmWindow {
public:
    using Clock = std::chrono::steady_clock;
    explicit IdleWarmWindow(std::chrono::milliseconds grace) : grace_(grace) {}

    bool enabled() const noexcept { return grace_.count() != 0; }
    void executed() noexcept { armed_ = true; }

    // Called only when idle. A measurement, stop or new work interrupts this window; a
    // subsequent idle boundary without actual execution must not renew it.
    template <class Now, class Wake, class Pulse, class Wait>
    void idle(Now now, Wake wake, Pulse pulse, Wait wait_until) {
        if (!std::exchange(armed_, false) || !enabled()) return;
        const auto end = now() + grace_;
        while (!wake() && now() < end) {
            if (!pulse()) break;
            wait_until(std::min(end, now() + std::chrono::milliseconds(10)));
        }
    }

private:
    std::chrono::milliseconds grace_;
    bool armed_ = false;
};

} // namespace ninfer::runtime
