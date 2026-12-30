#include "lazy_guest_writes.h"
#include <rex/logging/log_category.h>
#include <algorithm>
#include <chrono>
#include <vector>
namespace x360n::native {
namespace {
// Pending readback buffers above this are copied out, oldest first.
constexpr uint64_t kLazyBytes = 256ull << 20;
}
LazyGuestWrites::LazyGuestWrites(GuestMemoryMirror& mirror, rex::IPhysicalWriteWatch& watch, Retire retire, bool stats)
    : mirror_(mirror), watch_(watch), retire_(std::move(retire)), stats_(stats),
      pages_(std::make_unique<std::atomic<uint64_t>[]>((GuestMemoryMirror::kSize / mirror.page_size() + 63) / 64)) {
  listener_ = watch_.AddReadListener(*this);
}
LazyGuestWrites::~LazyGuestWrites() {
  // Results still left on the GPU reach guest memory before the read watches lose their listener.
  try { DeliverAll(); }
  catch (const std::exception& e) { REX_FATAL("Native: unsafe lazy resolve teardown: {}", e.what()); }
}
void LazyGuestWrites::Add(std::unique_ptr<Readback> readback, uint64_t size, GuestWriteback writes) {
  const uint32_t page = mirror_.page_size();
  std::vector<rex::PhysicalRange> reads;
  {
    auto lock = mirror_.Lock();
    // The newer bytes land over a covered older write, and a page the CPU wrote between them is
    // skipped for both (its epoch only grows).
    for (auto batch = batches_.begin(); batch != batches_.end();) {
      batch->writeback.TakeIf([&](const GuestWriteback::Write& old) {
        const bool covered = std::ranges::any_of(writes.writes(), [&](const GuestWriteback::Write& w) {
          return w.address <= old.address && uint64_t(w.address) + w.length >= uint64_t(old.address) + old.length;
        });
        dropped_ += covered;
        return covered;
      });
      if (!batch->writeback.empty()) { ++batch; continue; }
      bytes_ -= batch->size;
      retire_(std::move(batch->readback), false);
      batch = batches_.erase(batch);
    }
    // Bounded host memory: copy out the oldest results before holding more.
    while (bytes_ + size > kLazyBytes && !batches_.empty()) {
      const auto& write = batches_.front().writeback.writes().front();
      DeliverLocked(write.address, write.length);
    }
    for (const auto& w : writes.writes()) {
      for (uint32_t p = w.address / page, last = (w.address + w.length - 1) / page; p <= last; ++p)
        pages_[p / 64].fetch_or(uint64_t(1) << (p % 64), std::memory_order_relaxed);
      reads.push_back({w.address, w.length});
    }
    bytes_ += size;
    batches_.push_back({std::move(readback), size, std::move(writes)});
  }
  // The guest observes this sync only after the packet that caused it: the pages are watched by then.
  for (const auto& range : reads) watch_.WatchPhysicalReads(range);
}
bool LazyGuestWrites::Overlaps(uint32_t address, uint32_t length) const {
  if (!length || address >= GuestMemoryMirror::kSize) return false;
  const uint32_t page = mirror_.page_size();
  const uint32_t last = uint32_t(std::min<uint64_t>(uint64_t(address) + length, GuestMemoryMirror::kSize) - 1) / page;
  const uint32_t first = address / page;
  for (uint32_t i = first / 64; i <= last / 64; ++i) {
    uint64_t mask = ~uint64_t{0};
    if (i == first / 64) mask <<= first % 64;
    if (i == last / 64) mask &= ~uint64_t{0} >> (63 - last % 64);
    if (pages_[i].load(std::memory_order_acquire) & mask) return true;
  }
  return false;
}
rex::PhysicalRange LazyGuestWrites::DeliverLocked(uint32_t address, uint32_t length) {
  const uint64_t page = mirror_.page_size();
  uint64_t first = address / page * page, end = (uint64_t(address) + std::max(length, 1u) + page - 1) / page * page;
  bool pending = false;
  // Pages a delivered write touches lose their watch, so every write on them goes too.
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto& batch : batches_)
      for (const auto& w : batch.writeback.writes()) {
        const uint64_t w_first = w.address / page * page, w_end = (uint64_t(w.address) + w.length + page - 1) / page * page;
        if (w_first >= end || w_end <= first) continue;
        pending = true;
        if (w_first < first || w_end > end) { first = std::min(first, w_first); end = std::max(end, w_end); grew = true; }
      }
  }
  if (!pending) return {};
  for (auto batch = batches_.begin(); batch != batches_.end();) {
    if (!batch->writeback.Overlaps(uint32_t(first), uint32_t(end - first))) { ++batch; continue; }
    const auto start = std::chrono::steady_clock::now();
    if (batch->readback->Wait() && stats_) {
      ++waits_;
      wait_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }
    const uint8_t* mapped = batch->readback->Map();
    batch->writeback.TakeIf([&](const GuestWriteback::Write& w) {
      if (w.address >= end || uint64_t(w.address) + w.length <= first) return false;
      mirror_.CopyReadbackToGuestLocked(w.address, mapped + w.offset, w.length, w.cpu_generations);
      if (stats_) delivered_bytes_ += w.length;
      return true;
    });
    batch->readback->Unmap();
    if (!batch->writeback.empty()) { ++batch; continue; }
    bytes_ -= batch->size;
    retire_(std::move(batch->readback), true);
    batch = batches_.erase(batch);
  }
  for (uint64_t p = first / page; p < end / page; ++p)
    pages_[p / 64].fetch_and(~(uint64_t(1) << (p % 64)), std::memory_order_release);
  if (stats_) ++deliveries_;
  return {uint32_t(first), uint32_t(end - first)};
}
rex::PhysicalRange LazyGuestWrites::OnPhysicalRead(rex::PhysicalRange range) {
  try { return DeliverLocked(range.address, range.length); }
  catch (const std::exception& e) { REXLOG_ERROR("Native lazy resolve delivery failed: {}", e.what()); return {}; }
}
void LazyGuestWrites::Deliver(uint32_t address, uint32_t length) {
  if (!Overlaps(address, length)) return;
  auto lock = mirror_.Lock();
  DeliverLocked(address, length);
}
void LazyGuestWrites::DeliverAll() {
  auto lock = mirror_.Lock();
  while (!batches_.empty()) {
    const auto& write = batches_.front().writeback.writes().front();
    DeliverLocked(write.address, write.length);
  }
}
void LazyGuestWrites::LogStats() {
  auto lock = mirror_.Lock();
  REXLOG_INFO("Native lazy resolve pending_batches={} pending_mb={} dropped_writes={} deliveries={} delivered_mb={} waits={} wait_ms={}",
      batches_.size(), bytes_ >> 20, dropped_, deliveries_.load(), delivered_bytes_.load() >> 20,
      waits_.load(), wait_ns_.load() / 1000000);
}
}
