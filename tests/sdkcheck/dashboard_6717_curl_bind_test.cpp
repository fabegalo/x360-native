// The original 6717/6770 dashboards bind seven callbacks and a size word.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "kernel/kernel_fixture.h"
#include "xam/xam_state.h"
#include <rex/memory/endian.h>
#include <array>
#include <vector>

extern "C" void __imp__CurlBindFunctionTable(PPCContext&, uint8_t*);

TEST_CASE("Legacy Curl callback binding belongs to one title and preserves guest state",
          "[sdk][dashboard-curl-binding]") {
  const auto revision = GENERATE(6717u, 6770u);
  rex::test::KernelFixture fixture;
  CHECK(rex::xam::CurrentXAM().GetCurlFunctionTable() == 0);
  fixture.RunOnGuestThread([&](rex::test::Caller& caller) {
    const auto table = caller.Alloc(64); REQUIRE(table);
    auto* base = caller.GetBase();
    const std::array<uint32_t, 8> words{0x92587390, 0x925876C8, 0x92587888, 0x92587970,
                                       0x92587A08, 0x92587B08, 0x92587C98, 0x18};
    for (size_t i = 0; i < words.size(); ++i)
      rex::memory::store_and_swap<uint32_t>(base + table + 4 * i,
          words[i] + (revision == 6770 && i < 7 ? 0x80 : 0));
    const std::vector<uint8_t> before(base + table, base + table + 64);
    PPCContext ctx{}; ctx.r3.u64 = table; ctx.r4.u64 = 0x11111111;
    ctx.r5.u64 = 0x22222222; ctx.lr = revision == 6770 ? 0x9210F24C : 0x9210F1F4;
    __imp__CurlBindFunctionTable(ctx, base);
    CHECK(rex::xam::CurrentXAM().GetCurlFunctionTable() == table);
    CHECK(ctx.r3.u64 == table); CHECK(ctx.r4.u64 == 0x11111111);
    CHECK(ctx.r5.u64 == 0x22222222);
    CHECK(std::vector<uint8_t>(base + table, base + table + 64) == before);
    // A later binding replaces the pointer, without copying or modifying callback bytes.
    ctx.r3.u64 = table + 32;
    __imp__CurlBindFunctionTable(ctx, base);
    CHECK(rex::xam::CurrentXAM().GetCurlFunctionTable() == table + 32);
    CHECK(std::vector<uint8_t>(base + table, base + table + 64) == before);
  });
}
