#pragma once

#include "core/sha256.h"

#include <bit>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

namespace ninfer::price_profile {

// Probe direct aggregate initialization, not sizeof(T): padding, addresses, and ABI
// object representations must never become persistent identities.
struct AnyField {
    template<class T> operator T() const;
};
template<class T, std::size_t... I>
constexpr bool fits(std::index_sequence<I...>) {
    return requires { T{(void(I), AnyField{})...}; };
}
template<class T, std::size_t N = 0>
consteval std::size_t arity() {
    if constexpr (N == 65 || !fits<T>(std::make_index_sequence<N + 1>{})) return N;
    else return arity<T, N + 1>();
}
template<class T, class F>
void fields(T& object, F visit) {
    constexpr auto N = arity<std::remove_cv_t<T>>();
    if constexpr (N == 0) {
        static_assert(std::is_empty_v<T>, "price profile cannot decompose this type");
        visit();
    }
#include "ninfer_price_fields.inl"
}

// Explicit per-member exclusions use member addresses, not field positions or types.
template<class T, class Field>
bool excluded(const T& object, const Field& field) {
    if constexpr (requires { price_exclusions(object); }) {
        return std::apply([&](const auto&... ignored) {
            return ((static_cast<const void*>(&field) == static_cast<const void*>(&ignored) &&
                     std::is_same_v<Field, std::remove_cvref_t<decltype(ignored)>>) || ...);
        }, price_exclusions(object));
    } else return false;
}

template<class T> constexpr bool is_optional = false;
template<class T> constexpr bool is_optional<std::optional<T>> = true;
template<class T> constexpr bool is_shared = false;
template<class T> constexpr bool is_shared<std::shared_ptr<T>> = true;
template<class T> constexpr bool is_variant = false;
template<class... T> constexpr bool is_variant<std::variant<T...>> = true;
template<class T> constexpr bool is_callback = false;
template<class R, class... A> constexpr bool is_callback<std::function<R(A...)>> = true;
template<class T> constexpr bool is_sequence = std::is_array_v<T>;
template<class T, std::size_t N> constexpr bool is_sequence<std::array<T, N>> = true;
template<class T, std::size_t N> constexpr bool is_sequence<std::span<T, N>> = true;
template<class T, class A> constexpr bool is_sequence<std::vector<T, A>> = true;
template<class K, class V, class C, class A>
constexpr bool is_sequence<std::map<K, V, C, A>> = true;
template<class T> constexpr bool is_tuple = false;
template<class... T> constexpr bool is_tuple<std::tuple<T...>> = true;
template<class A, class B> constexpr bool is_tuple<std::pair<A, B>> = true;

class Fingerprint {
    crypto::Sha256 hash_;

    void number(std::uint64_t n) {
        std::array<std::byte, 8> bytes;
        for (auto& b : bytes) { b = std::byte(n & 255); n >>= 8; }
        hash_.update(bytes);
    }
    void tag(char c) { hash_.update(std::as_bytes(std::span(&c, 1))); }
    template<class T, class F> void member(const T& parent, const F& field) {
        if (excluded(parent, field)) tag('-');
        else append(field);
    }
public:
    template<class T> void append(const T& value) {
        if constexpr (requires { price_projection(value); }) {
            tag('p'); append(price_projection(value));
        } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
            tag('i'); number(static_cast<std::uint64_t>(value));
        } else if constexpr (std::is_floating_point_v<T>) {
            tag('f');
            if constexpr (sizeof(T) == 4) number(std::bit_cast<std::uint32_t>(value));
            else number(std::bit_cast<std::uint64_t>(value));
        } else if constexpr (std::same_as<T, std::string> || std::same_as<T, std::string_view>) {
            tag('s'); number(value.size()); hash_.update(std::as_bytes(std::span(value)));
        } else if constexpr (std::same_as<T, std::filesystem::path>) {
            append(value.generic_string());
        } else if constexpr (is_optional<T> || is_shared<T>) {
            tag(value ? '+' : '0'); if (value) append(*value);
        } else if constexpr (is_variant<T>) {
            tag('v'); number(value.index()); std::visit([&](const auto& v) { append(v); }, value);
        } else if constexpr (is_sequence<T>) {
            tag('r'); number(std::ranges::size(value));
            for (const auto& v : value) append(v);
        } else if constexpr (is_tuple<T>) {
            tag('t'); number(std::tuple_size_v<T>);
            std::apply([&](const auto&... v) { (append(v), ...); }, value);
        } else if constexpr (std::is_aggregate_v<T>) {
            tag('a'); fields(value, [&](const auto&... v) {
                number(sizeof...(v)); (member(value, v), ...);
            });
        } else if constexpr (std::is_pointer_v<T>) {
            tag(value ? '+' : '0');
            if (value) {
                // Only borrow a pointee that explicitly supplies a value projection.
                if constexpr (requires { price_projection(*value); }) append(*value);
                else throw std::invalid_argument("unclassified pointer in speculative price profile");
            }
        } else if constexpr (is_callback<T>) {
            // No address, RTTI name, opaque object bytes or "unknown" sentinel. A
            // newly introduced opaque field cannot accidentally compare equal.
            throw std::invalid_argument("unclassified opaque field in speculative price profile");
        } else {
            static_assert(sizeof(T) == 0, "missing value encoding for speculative price profile");
        }
    }
    std::string finish() { return crypto::sha256_hex(hash_.finish()); }
};

template<class... T> std::string digest(const T&... value) {
    Fingerprint f;
    (f.append(value), ...);
    return f.finish();
}
} // namespace ninfer::price_profile
