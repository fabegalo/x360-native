#pragma once
#include <xxhash.h>
#include <array>
#include <cstdint>

namespace x360n::native {
// Fixed-size descriptor keys stay inline. The map compares the full array,
// including any backend-specific view fields, even when hashes collide.
struct TextureKeyHash {
  template<class T, size_t N>
  size_t operator()(const std::array<T, N>& key) const noexcept {
    return size_t(XXH3_64bits(key.data(), N * sizeof(T)));
  }
};
}
