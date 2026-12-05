#include "runtime/engine/idle_warm_window.h"

#include <iostream>
#include <stdexcept>
#include <vector>

int main() {
    using namespace std::chrono_literals;
    using Window = ninfer::runtime::IdleWarmWindow;
    try {
        Window window(25ms);
        Window::Clock::time_point now{};
        std::vector<Window::Clock::duration> pulses;
        bool wake = false;
        const auto run = [&](Window& w, bool interrupt = false) {
            w.idle([&] { return now; }, [&] { return wake; }, [&] {
                pulses.push_back(now.time_since_epoch());
                return true;
            }, [&](auto until) { now = until; wake = interrupt; });
        };
        run(window);
        Window disabled(0ms);
        disabled.executed();
        run(disabled);
        if (!pulses.empty()) throw std::runtime_error("warmed before execution or while disabled");
        window.executed();
        run(window);
        run(window);
        if (pulses != std::vector<Window::Clock::duration>{0ms, 10ms, 20ms} ||
            now.time_since_epoch() != 25ms)
            throw std::runtime_error("idle pulses outlived the bounded grace interval");
        window.executed();
        run(window, true);
        wake = false;
        run(window);
        if (pulses.size() != 4 || pulses.back() != 25ms)
            throw std::runtime_error("wake interrupted or renewed the wrong idle window");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
