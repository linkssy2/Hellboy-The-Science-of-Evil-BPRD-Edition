#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gpu::state_equal {

// These draws need only equality. Compare the existing padded spans in register-sized
// chunks, with an early exit every 128 bytes for large constant banks. Wide is selected
// only inside the existing AVX2 dispatch in Banks.
template<size_t Bytes, bool Wide = false>
#ifdef __clang__
[[gnu::always_inline]]
#endif
inline bool Fixed(const void* left, const void* right) noexcept {
#if defined(_WIN32) && defined(__clang__) && defined(__x86_64__)
    constexpr size_t width = Wide ? 32 : 16;
    constexpr size_t group = Bytes >= 256 ? 128 : Bytes;
    static_assert(Bytes && group % width == 0 && Bytes % group == 0);
    using Vector = uint64_t __attribute__((vector_size(width)));
    const auto* a = static_cast<const uint8_t*>(left);
    const auto* b = static_cast<const uint8_t*>(right);
    for (size_t i = 0; i < Bytes; i += group) {
        Vector different{};
        for (size_t j = i; j < i + group; j += width) {
            Vector x, y;
            std::memcpy(&x, a + j, width);
            std::memcpy(&y, b + j, width);
            different |= x ^ y;
        }
        if (__builtin_reduce_or(different)) return false;
    }
    return true;
#else
    return std::memcmp(left, right, Bytes) == 0;
#endif
}

#ifdef __clang__
[[gnu::always_inline]]
#endif
inline bool Registers(const void* a, const void* b, size_t bytes) noexcept {
#if defined(_WIN32) && defined(__clang__) && defined(__x86_64__)
    switch (bytes) {
        case 64: return Fixed<64>(a, b);
        case 96: return Fixed<96>(a, b);
        case 160: return Fixed<160>(a, b);
    }
#endif
    return std::memcmp(a, b, bytes) == 0;
}

inline bool Declaration(const uint8_t* a, const void* right, size_t bytes) noexcept {
#if defined(_WIN32) && defined(__clang__) && defined(__x86_64__)
    const auto* b = static_cast<const uint8_t*>(right);
    if (bytes >= 32) {
        // Twelve-byte elements can leave a short tail. Overlap the final window within the declaration.
        const size_t last = bytes - 32;
        for (size_t i = 0; i < last; i += 32)
            if (!Fixed<32>(a + i, b + i)) return false;
        return Fixed<32>(a + last, b + last);
    }
#endif
    return std::memcmp(a, right, bytes) == 0;
}

} // namespace gpu::state_equal
