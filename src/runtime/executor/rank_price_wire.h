#pragma once

#include "core/price_refusal.h"
#include "distributed/wire.h"

#include <optional>
#include <utility>
#include <variant>

namespace ninfer::runtime {

// Keep the original successful response; only an empty profile introduces a
// typed refusal byte. A malformed reply or an unrelated worker failure is fatal.
template <class Attest>
void encode_rank_price(distributed::wire::Encoder& out, Attest&& attest) {
    try {
        out.string(attest());
    } catch (const price_profile::Refusal& error) {
        out.string({});
        out.u8(static_cast<std::uint8_t>(error.reason()));
    }
}

inline std::variant<std::string, SpeculativeCostTableRefusal>
decode_rank_price(distributed::wire::Decoder& in) {
    auto profile = in.string();
    if (!profile.empty()) {
        in.finish();
        return profile;
    }
    using Refusal = SpeculativeCostTableRefusal;
    const auto refusal = static_cast<Refusal>(in.u8());
    in.finish();
    switch (refusal) {
    case Refusal::UnattestedRank:
    case Refusal::UnattestedBuild:
    case Refusal::UnattestedDisk:
    case Refusal::UnattestedTransport:
        return refusal;
    default:
        throw std::runtime_error("invalid refusal in rank price profile response");
    }
}

inline std::vector<std::string>
decode_rank_prices(std::span<const distributed::wire::Payload> replies,
                   std::uint64_t plan, std::uint32_t attempt) {
    std::vector<std::string> profiles;
    profiles.reserve(replies.size());
    std::optional<SpeculativeCostTableRefusal> refusal;
    for (const auto& bytes : replies) {
        distributed::wire::Decoder in(bytes);
        if (in.u64() != plan || in.u32() != attempt)
            throw std::runtime_error("rank price profile belongs to another preparation attempt");
        auto reply = decode_rank_price(in);
        if (auto* profile = std::get_if<std::string>(&reply))
            profiles.push_back(std::move(*profile));
        else if (!refusal)
            refusal = std::get<SpeculativeCostTableRefusal>(reply);
    }
    if (refusal) throw price_profile::Refusal(*refusal, "a worker could not attest its price profile");
    return profiles;
}

} // namespace ninfer::runtime
