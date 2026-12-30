#pragma once
#include <gpu/xenos/xenos_settings.h>
#include "../quality/settings.h"
#include "../memory/scaled_resolve.h"
#include "../pipeline/shader_cache.h"
#include "../pipeline/pipeline_store.h"
#include "../pipeline/pipeline_workers.h"
#include "d3d12_commands.h"
#include "../commands/draw_types.h"
#include "../commands/memexport.h"
#include "../memory/guest_memory_mirror.h"
#include "../textures/texture_load.h"
#include "../textures/texture_key.h"
#include "../memory/guest_writeback.h"
#include "../memory/lazy_guest_writes.h"
#include "../commands/scanout_backend.h"
#include <gpu/xenos/command_processor.h>
#include <gpu/xenos/draw_state.h>
#include <gpu/xenos/host/d3d12/d3d12_provider.h>
#include <wrl/client.h>
#include <xxhash.h>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <d3d12sdklayers.h>
#include <atomic>
#include <chrono>
#include <future>
namespace x360n::native {
class D3D12HybridColor;
class D3D12Render {
  friend class D3D12HybridColor;
  const rex::gpu::XenosSettings& settings_;
  uint32_t forced_filtering_mask_ = 0;
  TextureFetchConstants texture_fetch_constants_;
  rex::IPhysicalWriteWatch& watch_;
  const NativeQualitySettings quality_ = GetNativeQualitySettings();
  const uint32_t scale_x_ = quality_.scale_x, scale_y_ = quality_.scale_y;
  const uint32_t edram_tile_count_ = settings_.GetEDRAMTileCount();
  const uint64_t edram_size_ = uint64_t(edram_tile_count_) * rex::xenos::kEDRAMTileSizeBytes * scale_x_ * scale_y_;
 public:
  explicit D3D12Render(rex::gpu::d3d12::D3D12Provider&, const rex::gpu::XenosSettings&, rex::IPhysicalWriteWatch&);
  ~D3D12Render();
  ShaderCache shaders;
  void SetPipelineDirectory(const std::filesystem::path& path) { pipeline_store_.SetDirectory(path); }
  void Draw(const rex::xenos::RegisterFile&, rex::IPhysicalMemory&,
      rex::gpu::Shader*, rex::gpu::Shader*, rex::xenos::PrimitiveType,
      uint32_t count, const DrawIndices*, DrawPurpose = DrawPurpose::kGuest);
  // With resolution scale, a front buffer holding scaled resolve data is
  // recorded as a linear scaled surface (output describes it) and its GPU
  // address is returned; with native_lazy_resolve, the mirror address of the 1x guest bytes;
  // otherwise 0 and the 1x guest bytes are presented.
  // Call before the presenting submission (Flush).
  D3D12_GPU_VIRTUAL_ADDRESS PrepareScanout(const ScanoutTexture& input, ScanoutTexture& output);
  void Resolve(const rex::xenos::RegisterFile&, rex::IPhysicalMemory&);
  SampleCounts ReadSampleCounts(bool counting_after);
  void SetSampleCounts(const SampleCounts&, bool visibility_only);
  // Diagnostic accounting only (native_stats): why a submission waited.
  enum FlushCause : unsigned { kFlushGuestSync, kFlushPresent, kFlushOverlap, kFlushCapacity, kFlushDrain, kFlushEager, kFlushCauses };
  void Flush(FlushCause);
  // Frame capture/replay: EDRAM + sample counter tail after all submitted work.
  EdramSnapshot ReadEdram();
  void WriteEdram(const EdramSnapshot&);
  bool stats_enabled() const { return stats_enabled_; }
  void CountPresent();
  void EndFrame();
  struct Performance {
    uint64_t submissions, waits, wait_ns, gpu_ticks, gpu_frequency, gpu_samples;
    uint64_t texture_views, texture_view_reuses;
    uint64_t gpu_index_draws, gpu_index_bytes, normalized_indices;
    std::array<uint64_t, 5> constant_uploads, constant_reuses, constant_bytes;
  };
  Performance performance() {
    if (stats_enabled_) CollectGpuTimestamps();
    return {serial_, fence_waits_ + (lazy_writes_ ? lazy_writes_->waits() : 0),
        flush_wait_ns_ + (lazy_writes_ ? lazy_writes_->wait_ns() : 0), gpu_busy_ticks_, timestamp_frequency_, gpu_timed_,
        texture_views_, texture_view_reuses_, gpu_index_draws_, gpu_index_bytes_, normalized_indices_,
        constant_uploads_, constant_reuses_, constant_bytes_};
  }
  // Guest synchronization point: publish recorded resolve/MEMEXPORT results.
  void CompleteGuestWrites(GuestSync source, uint32_t opcode) {
    if (writeback_.empty() && !pending_readback_batches_) return;
    if (stats_enabled_) { ++sync_sources_[source]; ++sync_opcodes_[opcode & 0xFF]; }
    if (!writeback_.empty()) {
      Flush(kFlushGuestSync);
      return;
    }
    // Only retired batches hold guest writes. Current EDRAM-only work need
    // not be submitted or waited on to publish those earlier results.
    uint64_t serial = 0;
    for (const auto& batch : batches_)
      if (!batch.writeback.empty()) serial = std::max(serial, batch.serial);
    if (serial) Wait(serial);
    PublishCompleted();
  }
  void SyncPacketRead(uint32_t address, uint32_t length, uint32_t opcode) {
    if (!GuestWritesOverlap(address, length)) return;
    if (stats_enabled_) ++sync_opcodes_[opcode & 0xFF];
    SyncGuestRead(address, length, kReadPacket);
  }
  // native_lazy_resolve: copies results still left on the GPU for the range to guest memory now,
  // as a CPU access would (Native's own reads of guest memory, replay checks).
  void DeliverGuestWrites(uint32_t address, uint32_t length);
 private:
  template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
  using PendingPipeline = std::shared_future<Ptr<ID3D12PipelineState>>;
  Ptr<ID3D12Resource> Buffer(uint64_t, D3D12_HEAP_TYPE, D3D12_RESOURCE_STATES, D3D12_RESOURCE_FLAGS = D3D12_RESOURCE_FLAG_NONE);
  struct UploadSlice {
    Ptr<ID3D12Resource> resource;
    uint64_t offset;
    D3D12_GPU_VIRTUAL_ADDRESS Address() const { return resource->GetGPUVirtualAddress() + offset; }
  };
  UploadSlice Upload(const void*, size_t);
  // Writable mapped range with the same fence lifetime as Upload.
  UploadSlice Reserve(size_t, uint8_t*& mapped);
  struct UploadPage { Ptr<ID3D12Resource> resource; uint8_t* mapped; uint64_t size, used; };
  std::vector<UploadPage> upload_pages_;
  size_t upload_page_index_ = 0;
  D3D12_GPU_VIRTUAL_ADDRESS Constants(const void*, size_t);
  // CPU copies of the exact packed draw constants, never read from the
  // write-combined upload heap. Each GPU address is immutable for this arena.
  struct DrawConstant { std::vector<uint8_t> bytes; D3D12_GPU_VIRTUAL_ADDRESS address = 0; };
  std::array<DrawConstant, 5> draw_constants_;
  std::array<uint64_t, 5> constant_uploads_{}, constant_reuses_{}, constant_bytes_{};
  D3D12_GPU_VIRTUAL_ADDRESS DrawConstants(unsigned root, const void*, size_t);
  // Last descriptor-index table of each stage (vertex, pixel), reused under the
  // same rule as DrawConstants: equal bytes within the same arena.
  std::array<DrawConstant, 2> texture_tables_;
  std::vector<uint32_t> texture_indices_;  // BindTextures scratch.
  void Transition(ID3D12Resource*, D3D12_RESOURCE_STATES&, D3D12_RESOURCE_STATES);
  void Barrier();
  std::unique_ptr<D3D12HybridColor> hybrid_color_;
  void EndHybridColor();
  void Wait(uint64_t serial);
  void RecycleBatch();
  void PublishCompleted();
  bool GuestWritesOverlap(uint32_t address, uint32_t length) const;
  // Resident guest memory mirror (memory_), created with the guest memory.
  GuestMemoryMirror& Mirror(rex::IPhysicalMemory&);
  std::unique_ptr<GuestMemoryMirror> mirror_;
  ScaledResolveCache scaled_{scale_x_, scale_y_};
  uint32_t textures_resolution_scaled_ = 0;
  // Records a copy of current guest bytes into memory_ (mirror upload).
  void UploadGuest(uint32_t address, uint32_t length);
  // Reserve before recording draw/resolve state: this may submit the batch.
  void ReserveReadback(uint64_t bytes);
  // Record a GPU-written range in already reserved readback storage.
  void QueueGuestWrite(uint32_t address, uint32_t length, const std::vector<uint64_t>* snapshot_epochs = nullptr);
  std::unordered_map<const rex::gpu::Shader*, bool> memexport_addresses_known_;
  // Before Native reads guest memory that a pending GPU write will change.
  enum ReadSite : unsigned { kReadIndices, kReadCpuTexture, kReadResolveRect, kReadPacket, kReadSites };
  void SyncGuestRead(uint32_t address, uint64_t length, ReadSite);
  uint64_t overlap_sites_[kReadSites]{};
  GuestWriteback writeback_;
  rex::IPhysicalMemory* guest_memory_ = nullptr;
  uint64_t readback_used_ = 0, overlap_flushes_ = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE Cpu(uint32_t, bool sampler = false);
  D3D12_GPU_DESCRIPTOR_HANDLE Gpu(uint32_t, bool sampler = false);
  uint32_t Views(uint32_t);
  uint32_t Samplers(uint32_t);
  D3D12_GPU_DESCRIPTOR_HANDLE MemoryTable(bool memexport);
  // Immutable views of persistent memory/EDRAM, separately for SRV and UAV
  // access. Retired with the descriptor arena; never overwrite a live table.
  std::array<uint32_t,2> arena_memory_tables_{UINT32_MAX,UINT32_MAX};
  // Loads or reuses the textures of a shader and writes its view and sampler
  // tables before the draw state is recorded; Tables binds them afterwards.
  struct TextureTables { D3D12_GPU_VIRTUAL_ADDRESS indices = 0; };
  TextureTables BindTextures(const rex::xenos::RegisterFile&, rex::IPhysicalMemory&, rex::gpu::DXBCShader&);
  void SetTextureTables(const TextureTables&, unsigned root);
  // Records a GPU load of guest bytes from memory_ into texture (COPY_DEST).
  // scaled: guest base/mip ranges read from GPU-resident scaled memory.
  struct ScaledSource { uint32_t base, base_bytes, mip, mip_bytes; };
  void LoadTextureGpu(const TextureLoadPlan&, ID3D12Resource* texture, const ScaledSource* scaled = nullptr);
  struct Scratch { Ptr<ID3D12Resource> buffer; uint64_t size, used; D3D12_RESOURCE_STATES state; };
  std::vector<Scratch> scratch_;
  Ptr<ID3D12RootSignature> load_root_;
  std::array<PendingPipeline, size_t(LoadShader::kCount)> load_pipelines_, load_pipelines_scaled_;
  // GPU-resident scaled resolve memory (d3d12_scaled.cpp): guest address *
  // scale area, as in the pinned D3D12TextureCache: reserved 2 GB buffers
  // starting every 1 GB share 16 MB heaps committed on first use.
  struct ScaledWindow { ID3D12Resource* resource; uint64_t offset; };
  ScaledWindow UseScaled(uint32_t start, uint64_t length, D3D12_RESOURCE_STATES);
  // Replicates 1x bytes into stale scaled pages of the range (pixel layout of
  // pixel_log2); mark: those pages are current once recorded (not for a
  // resolve, whose RangeWrittenByGpu retires them: it marks after that).
  void ReplicateScaled(uint32_t start, uint32_t length, unsigned pixel_log2, bool mark);
  struct ScaledBuffer { Ptr<ID3D12Resource> resource; D3D12_RESOURCE_STATES state; };
  std::vector<ScaledBuffer> scaled_buffers_;
  std::vector<Ptr<ID3D12Heap>> scaled_heaps_;
  std::vector<uint8_t> scaled_gigabytes_;  // Buffer currently accessing each GB.
  Ptr<ID3D12RootSignature> scaled_root_;
  PendingPipeline replicate_pipeline_, scaled_scanout_pipeline_;
  Ptr<ID3D12Resource> scanout_buffer_;
  uint64_t scanout_size_ = 0;
  D3D12_RESOURCE_STATES scanout_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  static void TextureWatch(void* context, void* data, uint64_t argument, bool by_gpu);
  Ptr<ID3D12RootSignature> ComputeRoot(unsigned constants, bool source);
  PendingPipeline ComputePSO(ID3D12RootSignature*, const void*, size_t);
  rex::gpu::d3d12::D3D12Provider& provider_;
  ID3D12Device* device_;
  Ptr<ID3D12InfoQueue> debug_;
  Ptr<ID3D12CommandAllocator> allocator_;
  Ptr<ID3D12GraphicsCommandList> list_;
  // Every command of the open list goes through cmd_ (see D3D12Commands).
  D3D12Commands cmd_;
  Ptr<ID3D12Fence> fence_;
  HANDLE event_{};
  uint64_t serial_ = 0;
  Ptr<ID3D12Resource> memory_, edram_, readback_;
  uint64_t readback_size_ = 0;
  size_t pending_readback_batches_ = 0;
  D3D12_RESOURCE_STATES memory_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
  D3D12_RESOURCE_STATES edram_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  // Pixel-to-EDRAM mapping of the ROV draws recorded since the last EDRAM UAV
  // barrier or state transition; empty right after one (see Draw).
  using EdramRovLayout = std::array<uint32_t, 22>;
  std::optional<EdramRovLayout> edram_rov_layout_;
  uint64_t edram_barriers_ = 0, edram_layout_barriers_ = 0;
  Ptr<ID3D12DescriptorHeap> views_, samplers_;
  uint32_t view_count_ = 0, sampler_count_ = 0;
  // Samplers already written into the current arena's heap, by exact
  // D3D12_SAMPLER_DESC bytes. Cleared with the arena (RecycleBatch).
  using SamplerKey = std::array<uint32_t, sizeof(D3D12_SAMPLER_DESC) / 4>;
  struct SamplerKeyHash { size_t operator()(const SamplerKey&) const; };
  std::unordered_map<SamplerKey, uint32_t, SamplerKeyHash> arena_samplers_;
  uint64_t sampler_reuses_ = 0;
  uint32_t Sampler(const D3D12_SAMPLER_DESC&);
  // Bindless texture descriptors are immutable within the recording arena.
  // The exact resource/view pair may be referenced by any number of draws;
  // retaining it once per view is sufficient until that arena's fence.
  using TextureViewKey = std::array<uint64_t,
      (sizeof(ID3D12Resource*) + sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) + 7) / 8>;
  struct TextureViewKeyHash { size_t operator()(const TextureViewKey&) const; };
  std::unordered_map<TextureViewKey, uint32_t, TextureViewKeyHash> arena_texture_views_;
  uint64_t texture_views_ = 0, texture_view_reuses_ = 0;
  uint32_t TextureView(ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC&);
  // Decoded binding of one fetch constant, by its exact register bits and the
  // binding fields that select a view or sampler. It only skips decoding: a
  // texture is reused while its cache entry exists (texture_evictions_) and no
  // write touched its pages (outdated), as in the content cache lookup.
  // Descriptor indices are valid in the arena that wrote them (arena_serial_).
  // Direct mapped; never used with resolution scale, whose views depend on
  // which pages hold scaled data.
  struct CachedTexture;
  using FetchKey = std::array<uint32_t, 7>;
  struct TextureBindingMemo {
    FetchKey key{};
    uint32_t index = 0;
    uint64_t arena = 0, evictions = 0;
    CachedTexture* entry = nullptr;  // Null for an inactive (null) view.
    bool set = false;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  };
  struct SamplerBindingMemo {
    FetchKey key{};
    uint32_t index = 0;
    uint64_t arena = 0;
    bool set = false;
    D3D12_SAMPLER_DESC sampler{};
  };
  static constexpr size_t kBindingMemos = 512;
  static size_t BindingMemoSlot(const FetchKey&);
  std::vector<TextureBindingMemo> texture_memos_{kBindingMemos};
  std::vector<SamplerBindingMemo> sampler_memos_{kBindingMemos};
  uint64_t arena_serial_ = 1, texture_evictions_ = 0;
  Ptr<ID3D12RootSignature> root_, root_tess_, copy_root_, clear_root_;
  std::vector<Ptr<ID3D12Resource>> transient_;
  // Three independent recording arenas. Queue ordering protects persistent
  // memory/EDRAM/textures; a fence protects each arena's mutable descriptors,
  // uploads, scratch regions and command allocator from premature reuse.
  struct RetiredBatch {
    uint64_t serial = 0;
    Ptr<ID3D12CommandAllocator> allocator;
    Ptr<ID3D12DescriptorHeap> views, samplers;
    std::vector<Ptr<ID3D12Resource>> transient;
    std::vector<UploadPage> uploads;
    std::vector<Scratch> scratch;
    Ptr<ID3D12Resource> readback;
    uint64_t readback_size = 0, readback_used = 0;
    GuestWriteback writeback;
  };
  std::array<RetiredBatch, 3> batches_;
  unsigned batch_index_ = 0;
  // Deferred writeback (native_lazy_resolve), never while capturing (LazyGuestWrites).
  const bool lazy_ = GetNativeSettings().lazy_resolve.Get() && GetNativeSettings().capture.Get().empty();
  // Guarded by the mirror lock: delivered or superseded lazy buffers.
  std::vector<std::pair<Ptr<ID3D12Resource>, uint64_t>> free_readbacks_;
  std::unique_ptr<LazyGuestWrites> lazy_writes_;
  void AddLazy();
  uint64_t fence_waits_ = 0, async_submissions_ = 0;
  // native_stats only: two timestamps bracket each submission of an arena and
  // are read once its fence has completed, never with an added wait.
  Ptr<ID3D12QueryHeap> timestamps_;
  Ptr<ID3D12Resource> timestamp_readback_;
  std::array<uint64_t, 3> timestamp_serials_{};
  uint64_t timestamp_frequency_ = 0, gpu_busy_ticks_ = 0, gpu_idle_ticks_ = 0, gpu_last_end_ = 0, gpu_timed_ = 0;
  void BeginGpuTimestamp();
  void EndGpuTimestamp();
  void CollectGpuTimestamps();
  void LogSubmissionStats();
  // Graphics pipelines by their whole description (zeroed, so padding is
  // fixed). A pipeline is created by pipeline_workers_ and bound through cmd_
  // while it may still be compiling; the submission waits for the pipelines
  // of its commands (Flush). A fixed-size key and a hash: no allocation or
  // ordered string compares per draw, and consecutive draws with the same
  // description reuse the previous entry without hashing. Entries are never
  // erased: their address identifies the bound pipeline (D3D12Commands) and
  // stays valid across rehashing.
  struct PipelineKey {
    std::array<uint8_t, sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC)> bytes;
    bool operator==(const PipelineKey&) const = default;
  };
  struct PipelineKeyHash {
    size_t operator()(const PipelineKey& key) const noexcept { return size_t(XXH3_64bits(key.bytes.data(), key.bytes.size())); }
  };
  std::unordered_map<PipelineKey, std::shared_future<Ptr<ID3D12PipelineState>>, PipelineKeyHash> pipelines_;
  PipelineKey last_pipeline_key_{};
  std::shared_future<Ptr<ID3D12PipelineState>>* last_pipeline_ = nullptr;
  Ptr<ID3D12PipelineState> CreatePipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC, uint64_t vs_hash, uint64_t ps_hash,
      rex::gpu::ShaderModificationKey vm, rex::gpu::ShaderModificationKey pm, uint32_t primitive, uint32_t msaa, unsigned planes, uint32_t mask, size_t id);
  void ReplayCommands();
  // Early submission: work recorded since the last submission and the
  // threshold (draws and resolves, one each).
  // Hardware default measured with scene replay; Microsoft software adapters stay off.
  const uint32_t eager_threshold_ = NativeEagerSubmitWork(
      provider_.GetAdapterVendorID() == rex::gpu::GraphicsProvider::GPUVendorID::kMicrosoft ? 0 : 128);
  const uint32_t eager_depth_ = NativeEagerSubmitDepth();
  uint32_t recorded_work_ = 0;
  void SubmitEarly();
  uint64_t pipeline_wait_ns_ = 0, pipeline_waits_ = 0;
  std::map<unsigned, std::vector<uint8_t>> rectangles_, polygon_points_;
  std::map<unsigned, std::vector<uint32_t>> points_;
  struct CachedTexture {
    Ptr<ID3D12Resource> resource;
    uint64_t bytes = 0, last_use = 0;
    // Atomic reads let resident hits avoid the global memory lock. Watch
    // installation/removal and handles remain protected by the mirror lock.
    alignas(std::atomic_ref<bool>::required_alignment) bool outdated = true;
    GuestMemoryMirror::WatchHandle watches[2]{};
  };
  void Unwatch(CachedTexture&);
  // Estimated host bytes; least recently bound entries go first.
  static constexpr uint64_t kTextureCacheBudget = 1024ull << 20;
  static constexpr size_t kTextureCacheEntries = 4096;
  uint64_t texture_use_ = 0;
  using TextureKey = std::array<uint32_t, 11>;
  std::unordered_map<TextureKey, CachedTexture, TextureKeyHash> textures_;
  uint64_t texture_cache_bytes_ = 0, texture_cache_hits_ = 0, gpu_texture_loads_ = 0, cpu_texture_loads_ = 0;
  bool texture_cache_enabled_ = true;
  bool rov_specialization_ = false;
  bool texture_cpu_ = false;
  std::array<std::vector<uint8_t>, 3> depth_shaders_;
  // Tail of the Native-owned EDRAM allocation; never part of guest EDRAM
  // addressing or resolves. Only the query variant of a shader accesses it.
  Ptr<ID3D12Resource> sample_counts_readback_;
  SampleCounts sample_counts_{};
  bool striped_counts_ = false;
  uint32_t SampleStorageBytes() const { return sizeof(SampleCounts)*(striped_counts_?256u:1u); }
  SampleCounts FoldSampleCounts(const void*) const;
  void ResetSampleCounts(const SampleCounts&);
  bool sample_counting_ = false;
  bool visibility_only_ = false;
  const std::vector<uint8_t>& RectangleShader(unsigned interpolators, unsigned clip_planes);
  Ptr<ID3D12RootSignature> downscale_root_;
  PendingPipeline downscale_pipeline_;
  std::array<PendingPipeline, 9> copy_pipelines_;
  std::array<PendingPipeline, 2> clear_pipelines_;
  uint64_t draw_count_ = 0, resolve_count_ = 0, empty_resolve_count_ = 0, present_count_ = 0;
  uint64_t invalid_vertex_fetches_ = 0, invalid_texture_fetches_ = 0;
  bool stats_enabled_ = false;
  uint64_t texture_ns_ = 0, resolve_ns_ = 0, flush_ns_ = 0;
  uint64_t texture_uploads_ = 0, texture_upload_bytes_ = 0;
  uint64_t draw_ns_ = 0, guest_upload_ns_ = 0, guest_upload_bytes_ = 0;
  // Opt-in draw phase timings; inclusive of any waits within that phase.
  uint64_t draw_prepare_ns_ = 0, draw_memory_ns_ = 0, draw_indices_ns_ = 0;
  uint64_t draw_bind_ns_ = 0, draw_issue_ns_ = 0, normalized_indices_ = 0;
  uint64_t gpu_index_draws_ = 0, gpu_index_bytes_ = 0;
  uint64_t shader_ns_ = 0;
  // Updated by pipeline workers.
  std::atomic<uint64_t> pipeline_ns_async_{0}, pipeline_thread_ns_async_{0}, pipeline_creations_{0};
  std::atomic<uint64_t> pipeline_disk_hits_{0}, pipeline_disk_rejects_{0};
  PipelineStore pipeline_store_;
  uint64_t flush_causes_[kFlushCauses]{}, flush_wait_ns_ = 0;
  uint64_t sync_sources_[kGuestSyncSources]{};
  uint64_t sync_opcodes_[256]{};
  // Guest present intervals of the current stats window (native_stats).
  std::vector<float> frame_ms_;
  std::chrono::steady_clock::time_point last_present_{}, window_start_{};
  // Declared last: destroyed first, before anything its running jobs use.
  std::unique_ptr<PipelineWorkers> pipeline_workers_;
  struct Timer {
    bool enabled; uint64_t& total; std::chrono::steady_clock::time_point start{};
    Timer(bool on, uint64_t& result) : enabled(on), total(result) { if (enabled) start = std::chrono::steady_clock::now(); }
    ~Timer() { if (enabled) total += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count(); }
  };
};
}
