#pragma once
#include "guest_memory_mirror.h"
#include "guest_writeback.h"
#include <rex/guest.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
namespace x360n::native {
// Experimental native_lazy_resolve, shared by Native D3D12 and Vulkan and never used while
// capturing: a submitted batch's resolve/MEMEXPORT results stay in its readback buffer, and
// guest syncs do not wait for them. The first CPU access to their pages (SDK read watches, any
// view), a Native read of guest memory, replay checks or teardown copy them to guest memory,
// oldest first over the transitive page closure. A page the CPU wrote after a result keeps the
// CPU bytes (epochs), and an older pending write inside a newer one is dropped.
// shortcut: command buffers a GPU write produced are read without delivery; no title is known to do it.
class LazyGuestWrites final : private rex::IPhysicalReadListener {
 public:
  // Freed readback buffers a backend keeps for reuse: a new 16 MB readback heap costs milliseconds.
  static constexpr size_t kFreeReadbacks = 16;
  // One submission's readback buffer, owned by the backend.
  class Readback {
   public:
    virtual ~Readback() = default;
    // Blocks until the submission's copies completed, on any thread; false if they already had.
    virtual bool Wait() = 0;
    virtual const uint8_t* Map() = 0;
    virtual void Unmap() {}
  };
  // Receives a buffer none of whose writes remain, under the mirror lock. executed: delivered
  // (its copies completed); otherwise superseded on the command thread, and they may still run.
  using Retire = std::function<void(std::unique_ptr<Readback>, bool executed)>;
  LazyGuestWrites(GuestMemoryMirror&, rex::IPhysicalWriteWatch&, Retire, bool stats);
  ~LazyGuestWrites();
  LazyGuestWrites(const LazyGuestWrites&) = delete;
  LazyGuestWrites& operator=(const LazyGuestWrites&) = delete;
  // Command thread, right after the submission: takes its writes and buffer (size bytes held),
  // then read-watches their pages before the guest can observe the sync.
  void Add(std::unique_ptr<Readback>, uint64_t size, GuestWriteback writes);
  // Without the lock: whether pending writes may touch the pages of the range.
  bool Overlaps(uint32_t address, uint32_t length) const;
  // Copies the pending writes on the range's pages to guest memory now, as a CPU access would.
  void Deliver(uint32_t address, uint32_t length);
  void DeliverAll();
  uint64_t waits() const { return waits_.load(); }
  uint64_t wait_ns() const { return wait_ns_.load(); }
  void LogStats();
 private:
  struct Batch { std::unique_ptr<Readback> readback; uint64_t size; GuestWriteback writeback; };
  // A CPU access to a watched page, on its own thread under the SDK watch lock (the mirror lock).
  rex::PhysicalRange OnPhysicalRead(rex::PhysicalRange) override;
  // Delivers every pending write on the pages of the range, then every write on the pages those
  // cover, oldest first; returns the delivered pages (nothing pending remains on them).
  rex::PhysicalRange DeliverLocked(uint32_t address, uint32_t length);
  GuestMemoryMirror& mirror_;
  rex::IPhysicalWriteWatch& watch_;
  const Retire retire_;
  const bool stats_;
  // Guarded by the mirror lock, which the SDK holds while a read watch fires.
  std::deque<Batch> batches_;
  uint64_t bytes_ = 0, dropped_ = 0;
  // Mirror pages holding pending writes: set under the lock, read without it.
  std::unique_ptr<std::atomic<uint64_t>[]> pages_;
  std::atomic<uint64_t> waits_{0}, wait_ns_{0}, deliveries_{0}, delivered_bytes_{0};
  // Declared after what the listener uses, so it is removed before them.
  rex::ScopeGuard listener_;
};
}
