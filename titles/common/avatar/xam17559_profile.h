#pragma once
#include <array>
#include <cstring>
#include <rex/kernel/heap.h>
#include <rex/memory/endian.h>

namespace x360n::avatar {
// Caller serializes access to the one original XAM image; nested calls restore it.
class ScopedXamProfile {
 public:
  ScopedXamProfile(rex::kernel::GuestAddressSpace& memory, uint32_t table, uint32_t coordinates = 1,
                   uint32_t protocol = 4)
      : memory_(memory), protocol_(Read(kProtocol)), coordinates_(Read(kCoordinates)) {
    std::memcpy(callbacks_.data(), memory_.TranslateVirtual(kCallbacks), callbacks_.size());
    Put(kProtocol, protocol);
    Put(kCoordinates, coordinates);
    std::memcpy(memory_.TranslateVirtual(kCallbacks), memory_.TranslateVirtual(table), callbacks_.size());
  }
  ~ScopedXamProfile() {
    Put(kProtocol, protocol_);
    Put(kCoordinates, coordinates_);
    std::memcpy(memory_.TranslateVirtual(kCallbacks), callbacks_.data(), callbacks_.size());
  }
  ScopedXamProfile(const ScopedXamProfile&) = delete;
  ScopedXamProfile& operator=(const ScopedXamProfile&) = delete;
 private:
  static constexpr uint32_t kProtocol = 0x81B4B238, kCoordinates = 0x81A975E0, kCallbacks = 0x81A975CC;
  uint32_t Read(uint32_t address) const {
    return rex::memory::load_and_swap<uint32_t>(memory_.TranslateVirtual(address));
  }
  void Put(uint32_t address, uint32_t value) {
    rex::memory::store_and_swap<uint32_t>(memory_.TranslateVirtual(address), value);
  }
  rex::kernel::GuestAddressSpace& memory_;
  uint32_t protocol_, coordinates_;
  std::array<uint8_t, 20> callbacks_;
};
}
