#pragma once

// FAST 1.1 wire primitives for the MOEX Spectra FAST gate.
//
// The Spectra templates use only mandatory constants and operator-less fields,
// so decoding is a straight walk over stop-bit encoded values: no dictionaries,
// no per-field presence-map bits. Everything here is allocation-free and
// bounds-checked through one sticky error flag instead of per-field branches
// in the caller.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace moex::fast {

struct Reader {
    const std::uint8_t* p{};
    const std::uint8_t* end{};
    bool ok{true};
    const std::uint8_t* mark{}; // start of the sequence entry being decoded

    [[nodiscard]] std::size_t remaining() const noexcept {
        return static_cast<std::size_t>(end - p);
    }
    std::uint64_t fail() noexcept {
        p = end;
        ok = false;
        return 0;
    }
};

// Consecutive operatorless nullable fields all encode absence as a single 0x80 byte.
template <std::size_t N> [[nodiscard]] inline bool consume_nulls(Reader& r) noexcept {
    static_assert(N > 0 && N <= 8);
    static constexpr std::uint8_t nulls[8] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    if (r.remaining() < N || std::memcmp(r.p, nulls, N) != 0)
        return false;
    r.p += N;
    return true;
}

template <class T> struct Opt {
    T value{};
    bool present{};

    explicit operator bool() const noexcept {
        return present;
    }
    [[nodiscard]] T value_or(T fallback) const noexcept {
        return present ? value : fallback;
    }
};

// ASCII field viewed in place. The final byte still carries the stop bit, so
// read characters through this type rather than through the raw pointer.
struct Ascii {
    const std::uint8_t* data{};
    std::uint32_t length{};

    [[nodiscard]] std::size_t size() const noexcept {
        return length;
    }
    [[nodiscard]] bool empty() const noexcept {
        return length == 0;
    }
    [[nodiscard]] char operator[](std::size_t index) const noexcept {
        return static_cast<char>(data[index] & 0x7F);
    }
    // First character, or 0 for an empty field. MDEntryType and friends are single characters.
    [[nodiscard]] char front() const noexcept {
        return length ? static_cast<char>(data[0] & 0x7F) : '\0';
    }
    [[nodiscard]] bool operator==(std::string_view other) const noexcept {
        if (other.size() != length)
            return false;
        if (length == 0)
            return true;
        return std::memcmp(data, other.data(), length - 1) == 0 && (*this)[length - 1] == other[length - 1];
    }
    // Copies at most capacity characters; returns the count written. No terminator is added.
    std::size_t copy(char* out, std::size_t capacity) const noexcept {
        const std::size_t count = length < capacity ? length : capacity;
        for (std::size_t i = 0; i < count; ++i)
            out[i] = (*this)[i];
        return count;
    }
    [[nodiscard]] std::string str() const {
        std::string out(length, '\0');
        copy(out.data(), length);
        return out;
    }
};

struct Decimal {
    std::int64_t mantissa{};
    std::int32_t exponent{};

    [[nodiscard]] double to_double() const noexcept {
        static constexpr double kPow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8, 1e9,
                                            1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18};
        const auto value = static_cast<double>(mantissa);
        if (exponent >= 0 && exponent <= 18)
            return value * kPow10[exponent];
        if (exponent < 0 && exponent >= -18)
            return value / kPow10[-exponent];
        return value * std::pow(10.0, exponent);
    }
    // Truncate toward zero on lost precision and clamp at the int64 limits on overflow.
    [[nodiscard]] std::int64_t scaled(std::int32_t decimals) const noexcept {
        std::int64_t value = mantissa;
        std::int64_t shift = std::int64_t{exponent} + decimals;
        for (; shift > 0 && value != 0; --shift) {
            if (value > INT64_MAX / 10)
                return INT64_MAX;
            if (value < INT64_MIN / 10)
                return INT64_MIN;
            value *= 10;
        }
        for (; shift < 0 && value != 0; ++shift)
            value /= 10;
        return value;
    }
    friend bool operator==(const Decimal&, const Decimal&) = default;
};

namespace detail {
// In the last group of a full-width field the encoded value can need one extra bit for NULL.
// This uncommon path checks the mathematical value before narrowing it to the template's type.
template <class T, bool Nullable>
[[nodiscard, gnu::noinline, gnu::cold]] inline Opt<T> full_width(Reader& r, const std::uint8_t* start) noexcept {
    constexpr std::size_t groups = (sizeof(T) * 8 + 1 + 6) / 7;
    if (static_cast<std::size_t>(r.p - start) == groups) {
        __int128 value = std::is_signed_v<T> && (*start & 0x40u) ? -1 : 0;
        for (const std::uint8_t* p = start; p < r.p; ++p)
            value = value * 128 + (*p & 0x7Fu);
        if constexpr (Nullable) {
            if (value == 0)
                return {};
            if (value > 0)
                --value;
        }
        if (value >= std::numeric_limits<T>::min() && value <= std::numeric_limits<T>::max())
            return {static_cast<T>(value), true};
    }
    r.fail();
    return {};
}

template <class T, bool Nullable> [[nodiscard]] inline Opt<T> integer(Reader& r) noexcept {
    const std::uint8_t* start = r.p;
    if (r.p < r.end) {
        const std::uint8_t first = *r.p++;
        // The large majority of optional fields are NULL or single-group values.
        // Check the declared width only on the multi-group path.
        std::uint64_t bits = first & 0x7Fu;
        if constexpr (std::is_signed_v<T>)
            bits = static_cast<std::uint64_t>(static_cast<std::int64_t>(bits ^ 0x40u) - 0x40);
        if (!(first & 0x80u)) {
            do {
                if (r.p == r.end) {
                    r.fail();
                    return {};
                }
                const std::uint8_t byte = *r.p++;
                bits = (bits << 7) | (byte & 0x7Fu);
                if (byte & 0x80u)
                    break;
            } while (true);
            if (r.p - start > static_cast<std::ptrdiff_t>(sizeof(T) * 8 / 7)) [[unlikely]]
                return full_width<T, Nullable>(r, start);
        }
        const T raw = static_cast<T>(bits);
        if constexpr (Nullable)
            return {static_cast<T>(raw - (raw > 0)), raw != 0};
        return {raw, true};
    }
    r.fail();
    return {};
}
} // namespace detail

[[nodiscard]] inline std::uint64_t read_u64(Reader& r) noexcept {
    return detail::integer<std::uint64_t, false>(r).value;
}
[[nodiscard]] inline std::int64_t read_i64(Reader& r) noexcept {
    return detail::integer<std::int64_t, false>(r).value;
}
[[nodiscard]] inline std::uint32_t read_u32(Reader& r) noexcept {
    return detail::integer<std::uint32_t, false>(r).value;
}
[[nodiscard]] inline std::int32_t read_i32(Reader& r) noexcept {
    return detail::integer<std::int32_t, false>(r).value;
}
[[nodiscard]] inline Opt<std::uint64_t> read_opt_u64(Reader& r) noexcept {
    return detail::integer<std::uint64_t, true>(r);
}
[[nodiscard]] inline Opt<std::int64_t> read_opt_i64(Reader& r) noexcept {
    return detail::integer<std::int64_t, true>(r);
}
[[nodiscard]] inline Opt<std::uint32_t> read_opt_u32(Reader& r) noexcept {
    return detail::integer<std::uint32_t, true>(r);
}
[[nodiscard]] inline Opt<std::int32_t> read_opt_i32(Reader& r) noexcept {
    return detail::integer<std::int32_t, true>(r);
}

namespace detail {
// Returns the raw stop-bit terminated run, including any zero preamble.
[[nodiscard]] inline Ascii read_ascii_run(Reader& r) noexcept {
    const std::uint8_t* start = r.p;
    while (r.p < r.end) {
        if (*r.p++ & 0x80u)
            return {start, static_cast<std::uint32_t>(r.p - start)};
    }
    r.fail();
    return {};
}
// A zero preamble escapes an initial NUL. The one-byte preamble alone encodes an empty string.
inline Ascii strip_ascii_preamble(Ascii run) noexcept {
    if (run.length && run.front() == '\0')
        return {run.data + 1, run.length - 1};
    return run;
}
} // namespace detail

[[nodiscard]] inline Ascii read_ascii(Reader& r) noexcept {
    const auto run = detail::read_ascii_run(r);
    if (run.length && run.data[0] && run.data[0] != 0x80u)
        return run;
    return detail::strip_ascii_preamble(run);
}

[[nodiscard]] inline Opt<Ascii> read_opt_ascii(Reader& r) noexcept {
    if (r.p == r.end) {
        r.fail();
        return {};
    }
    if (*r.p == 0x80u) {
        ++r.p;
        return {};
    }
    const auto run = detail::read_ascii_run(r);
    if (run.length && run.data[0] != 0)
        return {run, true};
    return {detail::strip_ascii_preamble(detail::strip_ascii_preamble(run)), r.ok};
}

// charset="unicode" fields are length-prefixed byte vectors (UTF-8).
[[nodiscard]] inline std::string_view read_bytes(Reader& r) noexcept {
    const std::uint64_t length = read_u64(r);
    if (length > r.remaining()) {
        r.fail();
        return {};
    }
    const std::string_view out(reinterpret_cast<const char*>(r.p), static_cast<std::size_t>(length));
    r.p += length;
    return out;
}

[[nodiscard]] inline Opt<std::string_view> read_opt_bytes(Reader& r) noexcept {
    const std::uint64_t raw = read_u64(r);
    if (raw == 0)
        return {{}, false};
    if (raw - 1 > r.remaining()) {
        r.fail();
        return {{}, false};
    }
    const std::string_view out(reinterpret_cast<const char*>(r.p), static_cast<std::size_t>(raw - 1));
    r.p += raw - 1;
    return {out, true};
}

[[nodiscard]] inline Decimal read_decimal(Reader& r) noexcept {
    const std::int32_t exponent = read_i32(r);
    if (exponent < -63 || exponent > 63) {
        r.fail();
        return {};
    }
    return {read_i64(r), exponent};
}

// A NULL exponent means the whole decimal is absent and no mantissa follows.
[[nodiscard, gnu::always_inline]] inline Opt<Decimal> read_opt_decimal(Reader& r) noexcept {
    if (r.p < r.end && *r.p == 0x80u) {
        ++r.p;
        return {};
    }
    const Opt<std::int32_t> exponent = read_opt_i32(r);
    if (!exponent.present)
        return {{}, false};
    if (exponent.value < -63 || exponent.value > 63) {
        r.fail();
        return {};
    }
    return {{read_i64(r), exponent.value}, true};
}

// Sequence lengths are validated against the bytes left: every entry costs at
// least one byte, so a hostile length cannot drive a long loop.
[[nodiscard]] inline std::uint32_t read_length(Reader& r) noexcept {
    const std::uint64_t length = read_u64(r);
    return length > r.remaining() ? static_cast<std::uint32_t>(r.fail()) : static_cast<std::uint32_t>(length);
}
[[nodiscard]] inline Opt<std::uint32_t> read_opt_length(Reader& r) noexcept {
    const Opt<std::uint64_t> length = read_opt_u64(r);
    if (length.present && length.value > r.remaining()) {
        r.fail();
        return {};
    }
    return {static_cast<std::uint32_t>(length.value), length.present};
}

// Spectra prefixes every UDP datagram with MsgSeqNum as a little-endian uint32.
inline constexpr std::size_t kPreambleSize = 4;

[[nodiscard]] inline std::uint32_t read_preamble(const std::uint8_t* packet) noexcept {
    return static_cast<std::uint32_t>(packet[0]) | static_cast<std::uint32_t>(packet[1]) << 8 |
           static_cast<std::uint32_t>(packet[2]) << 16 | static_cast<std::uint32_t>(packet[3]) << 24;
}

// Consumes the presence map and template id. Returns 0 on malformed input or
// when the message omits its template id, which the Spectra gate never does.
[[nodiscard]] inline std::uint32_t read_template_id(Reader& r) noexcept {
    if (r.p >= r.end || !(*r.p & 0x40u)) {
        r.fail();
        return 0;
    }
    while (r.p < r.end && !(*r.p & 0x80u))
        ++r.p;
    if (r.p >= r.end) {
        r.fail();
        return 0;
    }
    ++r.p;
    const std::uint32_t id = read_u32(r);
    return r.ok ? id : 0;
}

} // namespace moex::fast
