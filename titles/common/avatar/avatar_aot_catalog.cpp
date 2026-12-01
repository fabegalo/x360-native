#include "avatar_aot_catalog.h"

#include <rex/kernel/heap.h>
#include <rex/memory/endian.h>

#include <cstring>
#include <utility>

namespace x360n::avatar {
namespace {
constexpr uint32_t kSize = 0x20000, kGenerator = 0x1000, kPath = 0x400,
                   kOutput = 0x4000;
}
AotAvatarCatalog::AotAvatarCatalog(rex::kernel::GuestAddressSpace& memory,
                                   AvatarAotCall call)
    : memory_(memory), call_(std::move(call)) {}
AotAvatarCatalog::~AotAvatarCatalog() { Close(); }
void AotAvatarCatalog::Close() {
  if (!workspace_) return;
  if (constructed_) call_(0x8197BFF0, {workspace_});
  memory_.SystemHeapFree(workspace_);
  workspace_ = 0;
  constructed_ = ready_ = false;
}
uint32_t AotAvatarCatalog::Open(const std::string& guest_path) {
  if (workspace_ || guest_path.empty() || guest_path.size() >= 260)
    return kAssetsInvalid;
  workspace_ = memory_.SystemHeapAlloc(kSize, 0x1000);
  if (!workspace_) return kAssetsNoMemory;
  auto* host = memory_.TranslateVirtual<uint8_t*>(workspace_);
  std::memset(host, 0, kSize);
  std::memcpy(host + kPath, guest_path.c_str(), guest_path.size() + 1);
  call_(0x8197D1B0, {workspace_});
  constructed_ = true;
  auto hr = call_(0x8197D060, {workspace_, workspace_ + kPath, 1});
  if (!hr) {
    call_(0x8197FD38, {workspace_ + kGenerator});
    hr = call_(0x8197FDA0, {workspace_ + kGenerator, workspace_});
  }
  ready_ = hr == 0;
  if (hr) Close();
  return hr;
}
uint32_t AotAvatarCatalog::Generate(
    uint32_t body_mask, uint32_t count,
    std::vector<std::array<uint8_t, kMetadataSize>>& result) {
  result.clear();
  if (!ready_ || !body_mask || (body_mask & ~3u) || !count || count > 100)
    return kAssetsInvalid;
  const auto hr = call_(0x8197FF28, {workspace_ + kGenerator, body_mask, count,
                                     workspace_ + kOutput});
  if (hr) return hr;
  const auto* output =
      memory_.TranslateVirtual<const uint8_t*>(workspace_ + kOutput);
  for (uint32_t i = 0; i < count; ++i) {
    std::array<uint8_t, kMetadataSize> metadata;
    std::memcpy(metadata.data(), output + i * kMetadataSize, kMetadataSize);
    if (!(BodyType(metadata) & body_mask)) {
      result.clear();
      return kAssetsFailure;
    }
    result.push_back(metadata);
  }
  return 0;
}

uint32_t AotAvatarCatalog::BeginEnumeration(uint32_t user, uint32_t type, uint32_t mask,
                                           uint8_t body, uint32_t flags) {
  if (!ready_) return kAssetsInvalid;
  // Original reader vtable +0C; the F2/60000C adapter passes these five fields.
  return call_(0x8197C398, {workspace_, user, type, mask, body, flags});
}

uint32_t AotAvatarCatalog::Enumerate(uint32_t output, uint32_t count) {
  const auto rw = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
  if (!ready_ || !count || !memory_.IsGuestRangeAccessible(count, 4, rw)) return kAssetsInvalid;
  const auto capacity = rex::memory::load_and_swap<uint32_t>(memory_.TranslateVirtual(count));
  // Original 8197CE48 writes 708-byte records and the number actually returned.
  const uint64_t bytes = uint64_t(capacity) * 708;
  if (bytes > UINT32_MAX || (capacity && (!output || !memory_.IsGuestRangeAccessible(
          output, uint32_t(bytes), rex::kernel::kMemoryProtectWrite)))) return kAssetsInvalid;
  return call_(0x8197CE48, {workspace_, capacity, output, count});
}

uint32_t AotAvatarCatalog::EndEnumeration() {
  if (!ready_) return kAssetsInvalid;
  call_(0x8197C420, {workspace_});
  return 0;  // Original F2/60000E returns success after this void reader method.
}

uint32_t AotAvatarCatalog::LoadIcon(uint32_t asset_id, uint32_t flags,
                                    uint32_t count, uint32_t output) {
  const auto rw = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
  if (!ready_ || !asset_id || !count ||
      !memory_.IsGuestRangeAccessible(asset_id, 16, rex::kernel::kMemoryProtectRead) ||
      !memory_.IsGuestRangeAccessible(count, 4, rw)) return kAssetsInvalid;
  const auto bytes = rex::memory::load_and_swap<uint32_t>(memory_.TranslateVirtual(count));
  if (bytes && (!output || !memory_.IsGuestRangeAccessible(
          output, bytes, rex::kernel::kMemoryProtectWrite))) return kAssetsInvalid;
  // Built-in catalog IDs take the original synchronous branch. Downloaded
  // assets require XAM's cache/task service, outside this local catalog reader.
  const auto* id = memory_.TranslateVirtual<const uint8_t*>(asset_id);
  if (id[6] & 15) return 0x80004001;
  return call_(0x8196AB10, {asset_id, 1, flags, count, output, 0});
}
}  // namespace x360n::avatar
