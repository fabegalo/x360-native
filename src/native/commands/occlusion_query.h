#pragma once
#include <array>
#include <cstdint>
#include <stdexcept>
namespace x360n::native {
using SampleCounts = std::array<uint32_t, 8>;
inline bool VisibilityDrawEnabled(uint32_t condition, uint32_t low, uint32_t high) {
  if (!(condition & 0x100)) return true;
  const unsigned id = condition & 63;
  return ((id < 32 ? low : high) & (uint32_t(1) << (id & 31))) != 0;
}
// As in Xenos EVENT_WRITE_ZPD, zero disables the report. A nonzero
// destination must hold the complete snapshot in guest physical memory.
inline bool ZpdReportEnabled(uint32_t address) {
  if ((address & 3) || uint64_t(address) + sizeof(SampleCounts) > 0x20000000)
    throw std::runtime_error("Native ZPD: report outside aligned guest physical memory");
  return address != 0;
}
// The scan converter accumulates an internal result between BEGIN and END;
// PA_SC_VIZ_QUERY_STATUS is published at END and remains independently writable.
class VisibilityQueries {
 public:
  void Begin(unsigned id) {
    const auto bit = uint64_t(1) << id;
    active_ |= bit;
    visible_ &= ~bit;
  }
  void Accumulate(unsigned id, bool visible) {
    if (visible) visible_ |= uint64_t(1) << id;
  }
  bool End(unsigned id) {
    const auto bit = uint64_t(1) << id;
    if (!(active_ & bit)) throw std::runtime_error("Native visibility query: END without BEGIN");
    active_ &= ~bit;
    return (visible_ & bit) != 0;
  }
 private:
  uint64_t active_ = 0, visible_ = 0;
};
}
