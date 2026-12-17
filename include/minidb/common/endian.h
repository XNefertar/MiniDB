#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>


namespace minidb::common {
namespace detail {

template <std::integral T>
struct UnsignedTraits {
    using type = std::make_unsigned_t<T>;
};

template <>
struct UnsignedTraits<bool> {
    using type = std::uint8_t;
};

template <std::integral T>
using UnsignedOf = typename UnsignedTraits<T>::type;

} // namespace detail

template <std::integral T>
void EncodeLittleEndian(std::uint8_t* dst, T value) noexcept {
    using U = detail::UnsignedOf<T>;
    const auto unsigned_value = static_cast<U>(value);
    for (std::size_t i = 0; i < sizeof(U); ++i) {
        dst[i] = static_cast<std::uint8_t>(unsigned_value >> (8 * i));
    }
}

template <std::integral T>
T DecodeLittleEndian(const std::uint8_t* src) noexcept {
    using U = detail::UnsignedOf<T>;
    U value = 0;
    for (std::size_t i = 0; i < sizeof(U); ++i) {
        value |= static_cast<U>(static_cast<U>(src[i]) << (8 * i));
    }
    return static_cast<T>(value);
}

template <std::integral T>
void EncodeBigEndian(std::uint8_t* dst, T value) noexcept {
    using U = detail::UnsignedOf<T>;
    const auto unsigned_value = static_cast<U>(value);
    for (std::size_t i = 0; i < sizeof(U); ++i) {
        dst[sizeof(U) - 1 - i] = static_cast<std::uint8_t>(unsigned_value >> (8 * i));
    }
}

template <std::integral T>
T DecodeBigEndian(const std::uint8_t* src) noexcept {
    using U = detail::UnsignedOf<T>;
    U value = 0;
    for (std::size_t i = 0; i < sizeof(U); ++i) {
        value |= static_cast<U>(
            static_cast<U>(src[i]) << (8 * (sizeof(U) - 1 - i)));
    }
    return static_cast<T>(value);
}

} // namespace minidb::common