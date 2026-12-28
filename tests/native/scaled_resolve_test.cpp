#include <rex/kernel/heap.h>
#include <rex/memory/virtual_memory.h>
#include "kernel/kernel_fixture.h"
#include "kernel/title_context.h"
#include "kernel/title_state.h"
#include "../../src/native/memory/guest_buffer_blocks.h"
#include "../../src/native/memory/scaled_resolve.h"
#include "../../src/native/memory/physical_write.h"
#include "../../src/native/shaders/scaled_memory.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <vector>

using namespace x360n::native;

TEST_CASE("Native guest backing grows only for newly touched blocks", "[sdk][native-memory]") {
  GuestBufferBlocks<uint32_t> backing;
  constexpr auto block = backing.kBytes;
  constexpr auto size = GuestMemoryMirror::kSize;
  std::vector<uint32_t> offsets;
  auto allocate = [&](uint32_t offset, uint32_t bytes) {
    CHECK(bytes == block);
    offsets.push_back(offset);
    return offset + 1;
  };
  backing.Ensure(0, block, allocate);
  backing.Ensure(block - 1, 2, allocate);
  backing.Ensure(0, 2 * block, allocate);
  backing.Ensure(size, 0, allocate);
  backing.Ensure(size - 1, 1, allocate);
  CHECK(offsets == std::vector<uint32_t>{0, block, size - block});
  CHECK(backing.allocated == 3 * block);
  CHECK_THROWS_AS(backing.Ensure(size - 1, UINT32_MAX, allocate), std::out_of_range);
  CHECK_THROWS_AS(backing.Ensure(2 * block, 1, [](auto, auto) { return 0u; }), std::runtime_error);
  backing.Ensure(2 * block, 1, allocate);
  CHECK(backing.allocated == 4 * block);
  CHECK(backing.blocks[2] == 2 * block + 1);
}

TEST_CASE("Native scaled replication dispatch stays within GPU limits", "[sdk][native-memory]") {
  for (uint32_t sx = 1; sx <= 4; ++sx)
    for (uint32_t sy = 1; sy <= 4; ++sy) {
      const uint32_t area = sx * sy;
      uint32_t covered = 0;
      const uint32_t length = (1u << 20) + 4096;
      while (covered < length) {
        const auto chunk = std::min(length - covered, kScaledReplicateChunkBytes);
        CHECK((chunk * area / 4 + 63) / 64 <= 65535);
        CHECK(chunk % 16 == 0);  // Preserve the scaled layout's block alignment.
        covered += chunk;
      }
      CHECK(covered == length);
    }
}

TEST_CASE("Native scaled resolve mapping: the replication inverse matches the pinned layout", "[sdk][native-memory]") {
  for (auto [sx, sy] : {std::pair{2u, 2u}, std::pair{3u, 3u}, std::pair{3u, 2u}, std::pair{1u, 2u}})
    for (unsigned pixel_log2 = 0; pixel_log2 <= 4; ++pixel_log2) {
      const unsigned area = sx * sy;
      const uint32_t bytes = 512;
      // Every scaled byte is the subpixel of exactly one guest byte.
      std::vector<unsigned> hits(size_t(bytes) * area);
      for (uint32_t address = 0; address < bytes; ++address)
        for (unsigned s = 0; s < area; ++s) {
          const auto offset = ScaledResolveByteOffset(address, pixel_log2, sx, sy, s % sx, s / sx);
          REQUIRE(offset < hits.size());
          ++hits[offset];
          REQUIRE(ScaledResolveGuestByte(offset, pixel_log2, sx, sy) == address);
        }
      for (auto count : hits) REQUIRE(count == 1);
    }
}

TEST_CASE("Native readback copies unaligned runs around newer CPU pages", "[sdk][native-memory]") {
  rex::test::KernelFixture fixture;
  auto& memory = *rex::kernel::StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::TitleContext context(fixture.GetRuntime());
  const uint32_t page = uint32_t(rex::memory::GetPageSize());
  const uint32_t allocation = memory.SystemHeapAlloc(5 * page, page, rex::kernel::kSystemHeapPhysical);
  REQUIRE(allocation);
  const uint32_t base = memory.GetPhysicalAddress(allocation);
  REQUIRE(base % page == 0);
  auto* bytes = memory.TranslatePhysical<uint8_t*>(base);
  std::fill_n(bytes, 5 * page, 0x42);
  GuestMemoryMirror mirror(context, context, [](uint32_t, uint32_t) {});
  mirror.RequestRange(base, 5 * page);
  std::vector<uint64_t> epochs;
  mirror.RangeWrittenByGpu(base, 5 * page, &epochs);
  NotifyPhysicalWrite(context, base + 2 * page, page);
  // Resident again but still owned by a newer CPU epoch.
  mirror.RequestRange(base + 2 * page, page);
  std::vector<uint8_t> source(5 * page - 19);
  for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i % 251);
  std::vector<uint8_t> expected(5 * page, 0x42);
  std::copy(source.begin(), source.begin() + 2 * page - 7, expected.begin() + 7);
  std::copy(source.begin() + 3 * page - 7, source.end(), expected.begin() + 3 * page);
  mirror.CopyReadbackToGuest(base + 7, source.data(), uint32_t(source.size()), epochs);
  CHECK(std::equal(expected.begin(), expected.end(), bytes));
}

TEST_CASE("Native scaled resolve pages: stale runs, current pages and retirement", "[sdk][native-memory]") {
  rex::test::KernelFixture fixture;
  auto& memory = *rex::kernel::StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::TitleContext context(fixture.GetRuntime());
  const uint32_t allocated = memory.SystemHeapAlloc(4 * 4096, 4096, rex::kernel::kSystemHeapPhysical);
  REQUIRE(allocated);
  const uint32_t base = memory.GetPhysicalAddress(allocated);
  GuestMemoryMirror mirror(context, context, [](uint32_t, uint32_t) {});
  ScaledResolveCache cache(2, 2);
  cache.Attach(mirror);
  using Runs = std::vector<std::pair<uint32_t, uint32_t>>;
  // Nothing written at scale: one page-aligned run, no scaled data.
  CHECK(cache.Stale(base + 100, 2 * 4096) == Runs{{base, 3 * 4096}});
  CHECK_FALSE(cache.Overlaps(base, 4 * 4096));
  // A resolve covering page 1 (partially) makes the whole page current.
  mirror.RequestRange(base, 4 * 4096);
  mirror.RangeWrittenByGpu(base + 4096 + 256, 512);
  cache.MarkCurrent(base + 4096 + 256, 512, true);
  CHECK(cache.Overlaps(base + 4096, 1));
  CHECK_FALSE(cache.Overlaps(base, 4096));
  CHECK(cache.Stale(base, 4 * 4096) == Runs{{base, 4096}, {base + 2 * 4096, 2 * 4096}});
  // Replicated 1x pages are current but not resolution scaled: a CPU texture
  // next to a resolve target stays a 1x texture.
  cache.MarkCurrent(base + 2 * 4096, 4096, false);
  CHECK(cache.Stale(base + 2 * 4096, 4096).empty());
  CHECK_FALSE(cache.Overlaps(base + 2 * 4096, 4096));
  CHECK(cache.Overlaps(base + 4096, 2 * 4096));
  // A CPU write to the page retires its subpixels.
  mirror.RequestRange(base + 4096, 4096);
  *memory.TranslatePhysical<uint32_t*>(base + 4096) = 0x12345678;
  NotifyPhysicalWrite(context, base + 4096, 4);
  CHECK_FALSE(cache.Overlaps(base + 4096, 4096));
  CHECK(cache.Stale(base + 4096, 4096) == Runs{{base + 4096, 4096}});
  // Current again, then a non-scaled GPU write (memexport) retires it too.
  cache.MarkCurrent(base + 4096, 4096, true);
  CHECK(cache.Stale(base + 4096, 4096).empty());
  mirror.RangeWrittenByGpu(base + 4096 + 8, 4);
  CHECK(cache.Stale(base + 4096, 4096) == Runs{{base + 4096, 4096}});
  cache.Clear();
}
