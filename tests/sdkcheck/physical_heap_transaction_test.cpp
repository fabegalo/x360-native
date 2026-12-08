#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <future>
#include <thread>
#include <rex/kernel/heap.h>
#include <rex/memory/virtual_memory.h>

using namespace rex::kernel;

TEST_CASE("Rearming physical writes preserves holes and ends of protected runs",
          "[sdk][physical-transaction][physical-watch]") {
  GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  constexpr uint32_t guest_page = 65536;
  const auto host_page = static_cast<uint32_t>(rex::memory::GetPageSize());
  const uint32_t block = std::max(guest_page, host_page * 64);
  constexpr uint32_t start = 0xA4000000;
  auto* heap = static_cast<PhysicalHeap*>(memory.LookupHeap(start));
  const auto allocate = [&](uint32_t at, uint32_t size, uint32_t access) {
    return heap->AllocFixed(at, size, guest_page,
                            kMemoryAllocationReserve | kMemoryAllocationCommit, access);
  };
  const uint32_t writable = kMemoryProtectRead | kMemoryProtectWrite;
  REQUIRE(allocate(start, 2 * block, writable));
  REQUIRE(allocate(start + 2 * block, block, kMemoryProtectRead));
  // The fourth block is unmapped. The fifth is writable again.
  REQUIRE(allocate(start + 4 * block, block, writable));
  const auto arm = [&](uint32_t first, uint32_t last) {
    memory.EnablePhysicalMemoryAccessCallbacks(memory.GetPhysicalAddress(first),
                                               last - first + 1, true, false);
  };
  const auto consume = [&](uint32_t at) { return heap->TriggerCallbacks(at, 1, true, true, true); };
  // A fully armed bitmap word between fresh pages, then two kinds of gap.
  arm(start + block, start + 2 * block - 1);
  const uint32_t first = start + host_page + 7, last = start + 5 * block - host_page - 3;
  arm(first, last);
  arm(first, last);
  const auto host_access = [&](uint32_t at) {
    rex::memory::PageAccess access{};
    size_t length = 0;
    REQUIRE(rex::memory::QueryProtect(memory.TranslateVirtual(at), length, access));
    return access;
  };
  CHECK(host_access(start) == rex::memory::PageAccess::kReadWrite);
  CHECK(host_access(start + block - 1) == rex::memory::PageAccess::kReadOnly);
  CHECK(host_access(start + 4 * block) == rex::memory::PageAccess::kReadOnly);
  CHECK(host_access(last) == rex::memory::PageAccess::kReadOnly);
  CHECK(host_access(start + 5 * block - 1) == rex::memory::PageAccess::kReadWrite);
  CHECK_FALSE(consume(start));
  CHECK(consume(first));
  CHECK(consume(start + block - 1));
  CHECK(consume(start + block));
  CHECK(consume(start + 2 * block - 1));
  CHECK_FALSE(consume(start + 2 * block));
  CHECK_FALSE(consume(start + 3 * block));
  CHECK(consume(start + 4 * block));
  CHECK(consume(last));
  CHECK(host_access(last) == rex::memory::PageAccess::kReadWrite);
  CHECK_FALSE(consume(last));
  CHECK_FALSE(consume(start + 5 * block - 1));
}

TEST_CASE("Physical allocations serialize parent and alias metadata", "[sdk][physical-transaction]") {
  GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  for (uint32_t page : {0x1000u, 0x10000u, 0x1000000u}) {
    auto* heap = memory.LookupHeapByType(true, page);
    auto guard = memory.LockWatches();
    std::promise<void> entered;
    uint32_t address = 0;
    auto allocation = std::async(std::launch::async, [&] {
      entered.set_value();
      return heap->Alloc(page, page, kMemoryAllocationReserve | kMemoryAllocationCommit,
                         kMemoryProtectRead | kMemoryProtectWrite, true, &address);
    });
    entered.get_future().wait();
    const auto status = allocation.wait_for(std::chrono::milliseconds(100));
    guard.unlock();
    const bool allocated = allocation.get();
    CHECK(status == std::future_status::timeout);
    REQUIRE(allocated);
    CHECK(heap->Release(address));
  }
}

TEST_CASE("Concurrent physical reuse preserves allocation metadata and page counts",
          "[sdk][physical-transaction]") {
  GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  auto* heap = memory.LookupHeapByType(true, 0x1000);
  const auto free_before = heap->GetUnreservedPageCount();
  std::atomic<unsigned> failures{0};
  std::barrier start(3);
  auto work = [&] {
    start.arrive_and_wait();
    for (unsigned i = 0; i < 1000; ++i) {
      uint32_t address = 0;
      if (!heap->AllocRange(0xF8000000, 0xF810FFFF, 0x3000, 0x1000,
                            kMemoryAllocationReserve | kMemoryAllocationCommit,
                            kMemoryProtectRead | kMemoryProtectWrite, true, &address)) {
        ++failures;
        continue;
      }
      HeapAllocation allocation{};
      if (!heap->QueryRegionInfo(address, &allocation) ||
          allocation.allocation_base != address || allocation.allocation_size != 0x3000) ++failures;
      if (!heap->Release(address)) ++failures;
    }
  };
  std::thread first(work), second(work);
  start.arrive_and_wait();
  first.join(); second.join();
  CHECK(failures.load() == 0);
  CHECK(heap->GetUnreservedPageCount() == free_before);
}
