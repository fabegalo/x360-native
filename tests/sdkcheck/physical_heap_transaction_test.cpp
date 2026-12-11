#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <future>
#include <thread>
#include <vector>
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

TEST_CASE("Read watches provide data before the first access or write in every view",
          "[sdk][physical-transaction][physical-read-watch]") {
  GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  constexpr uint32_t guest_page = 65536;
  const auto host_page = static_cast<uint32_t>(rex::memory::GetPageSize());
  constexpr uint32_t start = 0xA4000000;
  auto* heap = static_cast<PhysicalHeap*>(memory.LookupHeap(start));
  REQUIRE(heap->AllocFixed(start, guest_page, guest_page,
                           kMemoryAllocationReserve | kMemoryAllocationCommit,
                           kMemoryProtectRead | kMemoryProtectWrite));
  const uint32_t physical = memory.GetPhysicalAddress(start);
  const auto host_access = [&](uint32_t at) {
    rex::memory::PageAccess access{};
    size_t length = 0;
    REQUIRE(rex::memory::QueryProtect(memory.TranslateVirtual(at), length, access));
    return access;
  };
  struct Log {
    GuestAddressSpace* memory;
    uint32_t physical, length;
    std::vector<char> order;
  } log{&memory, physical, 3 * host_page, {}};
  const auto provide = [](void* context, uint32_t address,
                          uint32_t length) -> std::pair<uint32_t, uint32_t> {
    auto& l = *static_cast<Log*>(context);
    l.order.push_back('r');
    if (address >= l.physical + l.length || address + length <= l.physical) return {0, 0};
    std::memset(l.memory->TranslatePhysical(l.physical), 0x5A, l.length);
    return {l.physical, l.length};
  };
  const auto invalidate = [](void* context, uint32_t, uint32_t,
                             bool) -> std::pair<uint32_t, uint32_t> {
    static_cast<Log*>(context)->order.push_back('w');
    return {0, UINT32_MAX};
  };
  void* reads = memory.RegisterPhysicalMemoryReadCallback(provide, &log);
  void* writes = memory.RegisterPhysicalMemoryInvalidationCallback(invalidate, &log);
  const auto arm = [&] {
    memory.EnablePhysicalMemoryAccessCallbacks(physical + 2 * host_page, host_page, true, false);
    memory.EnablePhysicalMemoryAccessCallbacks(physical, 3 * host_page, false, true);
  };
  using rex::memory::PageAccess;
  // The same bytes in a view that does not allocate them stay watched while the host reaches them.
  const uint32_t alias = 0xC0000000 + physical;
  const PageAccess alias_before = host_access(alias);
  arm();
  CHECK(host_access(start) == PageAccess::kNoAccess);
  CHECK(host_access(start + 2 * host_page) == PageAccess::kNoAccess);
  CHECK(host_access(start + 3 * host_page) == PageAccess::kReadWrite);
  if (alias_before != PageAccess::kNoAccess) CHECK(host_access(alias) == PageAccess::kNoAccess);
  // A read fault provides the bytes and unwatches them everywhere; the write watch stays.
  CHECK(memory.HandleAccessViolation(memory.TranslateVirtual(start + 5), false) ==
        AccessViolationResult::kResumed);
  CHECK(log.order == std::vector<char>{'r'});
  CHECK(host_access(start + host_page) == PageAccess::kReadWrite);
  CHECK(host_access(start + 2 * host_page) == PageAccess::kReadOnly);
  CHECK(host_access(alias) == alias_before);
  CHECK(*memory.TranslateVirtual(start + 5) == 0x5A);
  // A write fault provides the bytes before the invalidation, so the write lands over them.
  log.order.clear();
  std::memset(memory.TranslatePhysical(physical), 0, 3 * host_page);
  arm();
  CHECK(memory.HandleAccessViolation(memory.TranslateVirtual(start + 2 * host_page), true) ==
        AccessViolationResult::kResumed);
  CHECK(log.order == std::vector<char>({'r', 'w'}));
  CHECK(host_access(start + 2 * host_page) == PageAccess::kReadWrite);
  CHECK(*memory.TranslateVirtual(start + 2 * host_page) == 0x5A);
  // A notification after a physical write provides nothing and keeps the read watch.
  log.order.clear();
  arm();
  heap->TriggerCallbacks(start + 2 * host_page, 4, true, true);
  CHECK(log.order == std::vector<char>{'w'});
  CHECK(host_access(start + 2 * host_page) == PageAccess::kNoAccess);
  // A host access through the physical heap provides the bytes once.
  log.order.clear();
  memory.DeliverPhysicalMemoryReads(physical + host_page, 4);
  memory.DeliverPhysicalMemoryReads(physical + host_page, 4);
  CHECK(log.order == std::vector<char>{'r'});
  CHECK(host_access(start + 2 * host_page) == PageAccess::kReadWrite);
  memory.UnregisterPhysicalMemoryInvalidationCallback(writes);
  memory.UnregisterPhysicalMemoryReadCallback(reads);
  CHECK(heap->Release(start));
}

TEST_CASE("Read watches stay consistent when watched memory is protected or released",
          "[sdk][physical-transaction][physical-read-watch]") {
  GuestAddressSpace memory;
  REQUIRE(memory.Initialize());
  constexpr uint32_t guest_page = 65536;
  constexpr uint32_t start = 0xA4000000;
  auto* heap = static_cast<PhysicalHeap*>(memory.LookupHeap(start));
  const auto allocate = [&] {
    return heap->AllocFixed(start, guest_page, guest_page,
                            kMemoryAllocationReserve | kMemoryAllocationCommit,
                            kMemoryProtectRead | kMemoryProtectWrite);
  };
  REQUIRE(allocate());
  const uint32_t physical = memory.GetPhysicalAddress(start);
  const auto host_page = static_cast<uint32_t>(rex::memory::GetPageSize());
  const auto host_access = [&] {
    rex::memory::PageAccess access{};
    size_t length = 0;
    REQUIRE(rex::memory::QueryProtect(memory.TranslateVirtual(start), length, access));
    return access;
  };
  int provided = 0;
  const auto provide = [](void* context, uint32_t, uint32_t) -> std::pair<uint32_t, uint32_t> {
    ++*static_cast<int*>(context);
    return {0, 0};
  };
  const auto invalidate = [](void*, uint32_t, uint32_t, bool) -> std::pair<uint32_t, uint32_t> {
    return {0, UINT32_MAX};
  };
  void* reads = memory.RegisterPhysicalMemoryReadCallback(provide, &provided);
  void* writes = memory.RegisterPhysicalMemoryInvalidationCallback(invalidate, nullptr);
  using rex::memory::PageAccess;
  // A read only protection replaces the no access of the watch, so the data lands first.
  memory.EnablePhysicalMemoryAccessCallbacks(physical, host_page, false, true);
  REQUIRE(heap->Protect(start, guest_page, kMemoryProtectRead));
  CHECK(provided == 1);
  CHECK(host_access() == PageAccess::kReadOnly);
  REQUIRE(heap->Protect(start, guest_page, kMemoryProtectRead | kMemoryProtectWrite));
  memory.EnablePhysicalMemoryAccessCallbacks(physical, host_page, false, true);
  REQUIRE(host_access() == PageAccess::kNoAccess);
  // MmFreePhysicalMemory drops what was pending there. A stale read watch would make the next
  // allocation skip its watches: CPU writes would never invalidate GPU copies of the bytes.
  REQUIRE(heap->Release(start));
  CHECK(provided == 1);
  REQUIRE(allocate());
  memory.EnablePhysicalMemoryAccessCallbacks(physical, host_page, true, false);
  CHECK(host_access() == PageAccess::kReadOnly);
  memory.EnablePhysicalMemoryAccessCallbacks(physical, host_page, false, true);
  CHECK(host_access() == PageAccess::kNoAccess);
  memory.UnregisterPhysicalMemoryInvalidationCallback(writes);
  memory.UnregisterPhysicalMemoryReadCallback(reads);
  CHECK(heap->Release(start));
}
