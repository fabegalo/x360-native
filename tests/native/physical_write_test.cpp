#include <rex/kernel/heap.h>
#include <rex/memory/virtual_memory.h>
#include "kernel/kernel_fixture.h"
#include "kernel/title_context.h"
#include "kernel/title_state.h"
#include "../../src/native/memory/physical_write.h"
#include "../../src/native/memory/guest_memory_mirror.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <chrono>
#include <iostream>

using namespace x360n::native;
TEST_CASE("Native physical packet writes retire watches in every allocated alias", "[sdk][native-memory]") {
  rex::test::KernelFixture fixture;
  auto& memory = *rex::kernel::StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::TitleContext context(fixture.GetRuntime());
  const uint32_t allocated = memory.SystemHeapAlloc(4096,4096,rex::kernel::kSystemHeapPhysical);
  REQUIRE(allocated);
  for (auto [address,size] : {std::pair{allocated,4096u},std::pair{0xA4000000u,65536u},
                             std::pair{0xC8000000u,16u<<20}}) {
    if (address != allocated)
      REQUIRE(memory.LookupHeap(address)->AllocFixed(address,size,size,
          rex::kernel::kMemoryAllocationReserve|rex::kernel::kMemoryAllocationCommit,
          rex::kernel::kMemoryProtectRead|rex::kernel::kMemoryProtectWrite));
    struct Watch final : rex::IPhysicalWriteListener {
      uint32_t address; unsigned calls = 0;
      explicit Watch(uint32_t at) : address(at) {}
      rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool) override {
        if (range.address <= address && uint64_t(range.address) + range.length > address) ++calls;
        return {0, UINT32_MAX};
      }
    } watch(memory.GetPhysicalAddress(address));
    auto registration = context.AddWriteListener(watch);
    context.WatchPhysicalWrites({watch.address, 4});
    NotifyPhysicalWrite(context,watch.address,4);
    CHECK(watch.calls==1);
    NotifyPhysicalWrite(context,watch.address,4);
    CHECK(watch.calls==1); // one-shot until a reader rearms the watch
    registration.Reset();
  }
  unsigned uploads=0;
  GuestMemoryMirror mirror(context, context,[&](uint32_t,uint32_t){++uploads;});
  const auto physical=memory.GetPhysicalAddress(allocated);
  mirror.RequestRange(physical,4096);
  std::vector<uint64_t> old;
  mirror.RangeWrittenByGpu(physical,4,&old);
  *memory.TranslatePhysical<uint32_t*>(physical)=0x12345678;
  NotifyPhysicalWrite(context,physical,4);
  CHECK_FALSE(mirror.ReadbackCurrent(physical,physical,old));
  mirror.RequestRange(physical,4096);
  const uint32_t stale=0xDEADBEEF;
  mirror.CopyReadbackToGuest(physical,reinterpret_cast<const uint8_t*>(&stale),4,old);
  CHECK(*memory.TranslatePhysical<uint32_t*>(physical)==0x12345678);
  CHECK(uploads==2);
}

TEST_CASE("Native readback publishes only current pages and requested bytes", "[sdk][native-memory]") {
  rex::test::KernelFixture fixture;
  auto& heap = *rex::kernel::StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::TitleContext context(fixture.GetRuntime());
  const uint32_t page = uint32_t(rex::memory::GetPageSize());
  const uint32_t size = page * 6;
  const auto allocation = heap.SystemHeapAlloc(size, page, rex::kernel::kSystemHeapPhysical);
  REQUIRE(allocation);
  const auto address = heap.GetPhysicalAddress(allocation);
  auto* guest = heap.TranslatePhysical<uint8_t*>(address);
  GuestMemoryMirror mirror(context, context, [](uint32_t, uint32_t) {});
  const uint32_t start = 17, end = size - 9;
  std::vector<uint8_t> source(end - start);
  for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i % 251);
  std::fill_n(guest, size, 0xFF);
  std::vector<uint64_t> epochs;
  mirror.RangeWrittenByGpu(address + start, end - start, &epochs);
  std::vector<uint8_t> expected(size, 0xFF);
  std::copy(source.begin(), source.end(), expected.begin() + start);
  SECTION("all current") {
    REQUIRE(mirror.ReadbackCurrent(address + end - 1, address + start, epochs));
  }
  SECTION("invalid page followed by revalidated page with an older snapshot") {
    NotifyPhysicalWrite(context, address + 2 * page, 2 * page);
    mirror.RequestRange(address + 3 * page, page);
    std::fill(expected.begin() + 2 * page, expected.begin() + 4 * page, 0xFF);
  }
  mirror.CopyReadbackToGuest(address + start, source.data(), end - start, epochs);
  CHECK(std::equal(expected.begin(), expected.end(), guest));
}

TEST_CASE("Native resident GPU write notification cost", "[.native-watch-cost]") {
  rex::test::KernelFixture fixture;
  auto& heap = *rex::kernel::StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::TitleContext context(fixture.GetRuntime());
  GuestMemoryMirror mirror(context, context, [](uint32_t, uint32_t) {});
  constexpr uint32_t size = 3768320;
  const auto allocation = heap.SystemHeapAlloc(size, 4096, rex::kernel::kSystemHeapPhysical);
  REQUIRE(allocation);
  const auto address = heap.GetPhysicalAddress(allocation);
  for (uint32_t bytes : {16u, 32768u, size}) {
    std::vector<uint64_t> epochs;
    mirror.RangeWrittenByGpu(address, bytes, &epochs);
    const unsigned iterations = bytes == size ? 4096 : 32768;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < iterations; ++i)
      mirror.RangeWrittenByGpu(address, bytes, &epochs);
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
    CHECK(mirror.ReadbackCurrent(address + bytes - 1, address, epochs));
    std::cout << "watch_ms," << bytes << ',' << iterations << ',' << elapsed.count() << '\n';
  }
}
