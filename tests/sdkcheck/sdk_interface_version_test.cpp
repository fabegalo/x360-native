#include <catch2/catch_test_macros.hpp>
#include "kernel/kernel_fixture.h"
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/title_runtime.h>
#include <rex/module.h>
#include <cstdlib>

TEST_CASE("SDK module ABI lookup rejects an incompatible generation", "[sdk][module-abi]") {
  rex::test::KernelFixture fixture;
  const auto type = rex::kernel::IObjectTable::kInterface;
  auto* factory = rex::detail::GetAppInterfaceFactory();
  REQUIRE(factory);
  REQUIRE(type.version > 6);
  if (std::getenv("X360N_TEST_LEGACY_MODULE_ABI")) {
    // v0.13.1's extended object table must abort, rather than bind a new vtable.
    (void)factory->Find(type.name, 6);
    FAIL("An incompatible module ABI lookup unexpectedly returned");
  }
  CHECK(factory->Find(type.name, type.version) == &fixture.GetRuntime().GetObjectTable());
}
