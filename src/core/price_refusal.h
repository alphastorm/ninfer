#pragma once

#include "ninfer/speculative_cost_table.h"

#include <stdexcept>
#include <string>
#include <string_view>

namespace ninfer::price_profile {

class Refusal : public std::runtime_error {
public:
    explicit Refusal(SpeculativeCostTableRefusal reason, std::string_view detail = {})
        : std::runtime_error(message(reason, detail)), reason_(reason) {}

    [[nodiscard]] SpeculativeCostTableRefusal reason() const noexcept { return reason_; }

private:
    static std::string message(SpeculativeCostTableRefusal reason, std::string_view detail) {
        auto text = std::string("speculative cost table refused: ") +
                    speculative_cost_table_refusal_name(reason);
        if (!detail.empty()) text.append(": ").append(detail);
        return text;
    }
    SpeculativeCostTableRefusal reason_;
};

[[nodiscard]] inline bool is_sha256(std::string_view digest) noexcept {
    return digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == digest.npos;
}

} // namespace ninfer::price_profile
