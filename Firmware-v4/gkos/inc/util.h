#ifndef UTIL_H
#define UTIL_H

#include <type_traits>

template <typename T> constexpr size_t highest_bit_set(T x)
{
    if(x == 0)
        return ~((T)0);
    size_t ret = 0;
    using uT = std::make_unsigned_t<T>;
    auto xu = (uT)x;
    auto high_bit = (uT)1 << (sizeof(T) * 8 - 1);
    while((xu & high_bit) == 0)
    {
        xu <<= 1;
        ret++;
    }
    return sizeof(T) * 8 - ret - 1;
}

template <typename T> constexpr T align_power_2(T x)
{
    auto hb = highest_bit_set(x);
    auto hb_shift = (T)1 << hb;
    return (x + (hb_shift - 1)) & ~(hb_shift - 1);
}

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

// Combine multiple hashes
template <typename T>
inline void hash_combine(std::size_t& cur_hash, const T& new_val) noexcept {
    std::size_t h = std::hash<T>{}(new_val);

    cur_hash ^= h + 0x517cc1b727220a95ULL + (cur_hash << 6) + (cur_hash >> 2);
}

// Convenience helper to hash multiple fields at once
template <typename... Ts>
inline std::size_t hash_all(const Ts&... vals) noexcept {
    std::size_t seed = 0;
    (hash_combine(seed, vals), ...);
    return seed;
}

#endif
