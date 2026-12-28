#pragma once
#include "guest_memory_mirror.h"
#include <array>
#include <stdexcept>

namespace x360n::native {
// The first request for an invalid guest page uploads it before any GPU
// access, including resolve destinations and MEMEXPORT. Once backed, a block
// stays mapped across all invalidations and in-flight submissions.
template<class Handle>
struct GuestBufferBlocks {
  static constexpr uint32_t kBytes = 4u << 20;
  static constexpr uint32_t kCount = GuestMemoryMirror::kSize / kBytes;
  static_assert(kCount * kBytes == GuestMemoryMirror::kSize);
  std::array<Handle, kCount> blocks{};
  uint32_t allocated = 0;

  template<class Allocate>
  void Ensure(uint32_t start, uint32_t length, Allocate allocate) {
    if (!length) return;
    if (start >= GuestMemoryMirror::kSize || length > GuestMemoryMirror::kSize - start)
      throw std::out_of_range("Native: guest backing outside physical memory");
    const uint32_t last = (start + length - 1) / kBytes;
    for (uint32_t i = start / kBytes; i <= last; ++i) {
      if (blocks[i]) continue;
      blocks[i] = allocate(i * kBytes, kBytes);
      if (!blocks[i]) throw std::runtime_error("Native: missing guest buffer backing");
      allocated += kBytes;
    }
  }
};
}
