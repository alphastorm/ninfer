#pragma once

#include <string_view>

namespace ninfer::serve {

// This line runs on Linux and does not watch named events. Keep checking the
// manager's Windows event name at the config boundary; Linux uses SIGTERM.
[[nodiscard]] inline bool is_managed_stop_event_name(std::string_view name) {
    constexpr std::string_view global = "Global\\";
    constexpr std::string_view local  = "Local\\";
    constexpr std::string_view prefix = "NInfer-Serve-Stop-";
    if (name.starts_with(global))
        name.remove_prefix(global.size());
    else if (name.starts_with(local))
        name.remove_prefix(local.size());
    else
        return false;
    return name.starts_with(prefix) && name.size() == prefix.size() + 32 &&
           name.substr(prefix.size()).find_first_not_of("0123456789abcdef") == name.npos;
}

} // namespace ninfer::serve
