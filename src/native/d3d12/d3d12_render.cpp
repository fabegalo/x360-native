#include "../quality/settings.h"
#include <format>
#include "d3d12_render.h"
#include "d3d12_hybrid.h"
#include <atomic>
#include <gpu/xenos/pipeline/render_target/cache.h>
#include <rex/logging/log_category.h>
#include <gpu/xenos/xenos_settings.h>
#include <d3dcompiler.h>
#include <stdexcept>
#include <bit>
#include <cmath>
#include <algorithm>
#include <fstream>
#include <utility>
#include "../../supervisor/fs_io.h"






namespace x360n::native {
using namespace rex::gpu;
using rex::xenos::RegisterFile;
namespace xenos = rex::xenos;
using namespace rex::xenos;
namespace {
// The renderer's debug info queue (d3d12_debug=true), so that a failed call
// reports the debug layer's reason instead of only its HRESULT.
std::atomic<ID3D12InfoQueue*> g_info_queue{nullptr};
std::string DebugLayerMessages() {
  auto* queue = g_info_queue.load();
  if (!queue) return {};
  std::string text;
  const UINT64 count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
  for (UINT64 i = count > 6 ? count - 6 : 0; i < count; ++i) {
    SIZE_T bytes = 0;
    if (FAILED(queue->GetMessage(i, nullptr, &bytes)) || !bytes) continue;
    std::vector<uint8_t> storage(bytes);
    auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
    if (SUCCEEDED(queue->GetMessage(i, message, &bytes)) && message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING)
      text += std::string("; debug layer: ") + message->pDescription;
  }
  return text;
}
void Check(HRESULT hr, const char* what) {
  if (FAILED(hr))
    throw std::runtime_error(std::format("Native render: {} HRESULT={:08X}{}", what, uint32_t(hr), DebugLayerMessages()));
}
void Require(bool v, const char* what) { if (!v) throw std::runtime_error(std::string("Native: ") + what); }
}
D3D12Render::Ptr<ID3D12Resource> D3D12Render::Buffer(uint64_t bytes, D3D12_HEAP_TYPE type,
    D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
  D3D12_HEAP_PROPERTIES heap{}; heap.Type = type;
  D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = bytes;
  d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = flags;
  Ptr<ID3D12Resource> r;
  Check(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "buffer");
  return r;
}
D3D12Render::UploadSlice D3D12Render::Upload(const void* data, size_t bytes) {
  uint8_t* mapped;
  auto slice = Reserve(bytes, mapped);
  std::memcpy(mapped, data, bytes);
  return slice;
}
D3D12Render::UploadSlice D3D12Render::Reserve(size_t bytes, uint8_t*& mapped) {
  // Suballocate immutable ranges for this batch. RecycleBatch waits for its
  // own fence before reusing uploads, including texture copies and root CBVs.
  const uint64_t aligned = (uint64_t(bytes) + 511) & ~uint64_t(511);
  while (upload_page_index_ < upload_pages_.size() &&
      upload_pages_[upload_page_index_].size - upload_pages_[upload_page_index_].used < aligned)
    ++upload_page_index_;
  if (upload_page_index_ == upload_pages_.size()) {
    uint64_t size = std::max(aligned, uint64_t(4 * 1024 * 1024));
    auto resource = Buffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped; D3D12_RANGE empty{};
    Check(resource->Map(0, &empty, &mapped), "map upload arena");
    upload_pages_.push_back({resource, static_cast<uint8_t*>(mapped), size, 0});
  }
  auto& page = upload_pages_[upload_page_index_];
  const uint64_t offset = page.used; page.used += aligned;
  mapped = page.mapped + offset;
  return {page.resource, offset};
}
D3D12_GPU_VIRTUAL_ADDRESS D3D12Render::Constants(const void* p, size_t n) { return Upload(p, n).Address(); }
D3D12_GPU_VIRTUAL_ADDRESS D3D12Render::DrawConstants(unsigned root, const void* p, size_t n) {
  auto& cached = draw_constants_[root];
  // Compare the final packed bytes and their extent. A shader map, float bank,
  // system setting or guest register change is significant exactly when it
  // changes those bytes; pointer identity and dirty flags are insufficient.
  if (cached.address && cached.bytes.size() == n && !std::memcmp(cached.bytes.data(), p, n)) {
    if (stats_enabled_) ++constant_reuses_[root];
    return cached.address;
  }
  const auto address = Constants(p, n);
  cached.bytes.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
  cached.address = address;
  if (stats_enabled_) { ++constant_uploads_[root]; constant_bytes_[root] += n; }
  return address;
}
void D3D12Render::Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& before, D3D12_RESOURCE_STATES after) {
  if (before == after) return;
  D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
  cmd_.ResourceBarrier(1, &b); before = after;
}
void D3D12Render::Barrier() {
  D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = edram_.Get();
  cmd_.ResourceBarrier(1, &b);
  // Every earlier EDRAM access, ROV or not, is now ordered before later ones.
  edram_rov_layout_.reset();
  if (stats_enabled_) ++edram_barriers_;
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Render::Cpu(uint32_t i, bool s) {
  auto h = (s ? samplers_ : views_)->GetCPUDescriptorHandleForHeapStart();
  h.ptr += i * provider_.GetDescriptorSize(s ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE D3D12Render::Gpu(uint32_t i, bool s) {
  auto h = (s ? samplers_ : views_)->GetGPUDescriptorHandleForHeapStart();
  h.ptr += i * provider_.GetDescriptorSize(s ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); return h;
}
uint32_t D3D12Render::Views(uint32_t n) { Require(view_count_ + n <= 65536, "view heap exhausted"); auto i = view_count_; view_count_ += n; return i; }
uint32_t D3D12Render::Samplers(uint32_t n) { Require(sampler_count_ + n <= 2048, "sampler heap exhausted"); auto i = sampler_count_; sampler_count_ += n; return i; }
D3D12_GPU_DESCRIPTOR_HANDLE D3D12Render::MemoryTable(bool memexport) {
  auto& base=arena_memory_tables_[unsigned(memexport)];
  if (base!=UINT32_MAX) return Gpu(base);
  base=Views(3);
  D3D12_SHADER_RESOURCE_VIEW_DESC srv{}; srv.Format=DXGI_FORMAT_R32_TYPELESS;
  srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER; srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.Buffer.NumElements=GuestMemoryMirror::kSize/4; srv.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
  device_->CreateShaderResourceView(memexport ? nullptr : memory_.Get(),&srv,Cpu(base));
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav{}; uav.Format=DXGI_FORMAT_R32_TYPELESS;
  uav.ViewDimension=D3D12_UAV_DIMENSION_BUFFER; uav.Buffer.NumElements=GuestMemoryMirror::kSize/4;
  uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_RAW;
  device_->CreateUnorderedAccessView(memexport ? memory_.Get() : nullptr,nullptr,&uav,Cpu(base+1));
  uav.Format=DXGI_FORMAT_R32_UINT; uav.Buffer.NumElements=UINT(edram_size_/4)+SampleStorageBytes()/4; uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_NONE;
  device_->CreateUnorderedAccessView(edram_.Get(),nullptr,&uav,Cpu(base+2));
  return Gpu(base);
}
D3D12Render::D3D12Render(rex::gpu::d3d12::D3D12Provider& provider, const rex::gpu::XenosSettings& settings, rex::IPhysicalWriteWatch& watch)
    : settings_(settings), watch_(watch), shaders(settings, provider.GetSettings(), scale_x_, scale_y_, edram_tile_count_),
      provider_(provider), device_(provider.GetDevice()) {
  REXLOG_INFO("Native D3D12 early submission: threshold={} queued_depth={}", eager_threshold_, eager_depth_);
  stats_enabled_ = GetNativeSettings().stats.Get();
  texture_cache_enabled_ = GetNativeSettings().texture_cache.Get();
  texture_cpu_ = GetNativeSettings().texture_cpu.Get();
  striped_counts_ = GetNativeSettings().d3d12_striped_sample_counts.Get();
  static_assert(DXBCShaderTranslator::Modification::kNativeSampleCountBuckets==256);
  REXLOG_INFO("Native D3D12 sample counter buckets={}",striped_counts_?256:1);
  if (GetNativeSettings().lazy_resolve.Get())
    REXLOG_INFO("Native D3D12 lazy resolve (experimental): {}", lazy_ ? "on" : "off while capturing");
  pipeline_workers_ = std::make_unique<PipelineWorkers>(NativePipelineThreads());
  device_->QueryInterface(IID_PPV_ARGS(&debug_));
  g_info_queue = debug_.Get();
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  Check(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)), "feature query");
  Require(options.ROVsSupported, "D3D12 rasterizer ordered views required");
  Require(options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2, "D3D12 resource binding tier 2 required");
  Check(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)), "allocator");
  Check(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr, IID_PPV_ARGS(&list_)), "command list");
  cmd_.Attach(list_.Get());
  cmd_.SetStateFilter(NativeRedundantStateFilter());
  Check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "fence");
  event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); Require(event_ != nullptr, "fence event");
  memory_ = Buffer(0x20000000, D3D12_HEAP_TYPE_DEFAULT, memory_state_, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  edram_ = Buffer(edram_size_ + SampleStorageBytes(), D3D12_HEAP_TYPE_DEFAULT, edram_state_, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  Check(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views_)), "views");
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER; hd.NumDescriptors = 2048;
  Check(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&samplers_)), "samplers");
  // Fixed binding ABI of the shared translator. Submission and resources are Native-owned.
  D3D12_ROOT_PARAMETER p[10]{};
  const unsigned cb[] = {0, 1, 1, 2, 3};
  for (unsigned i = 0; i < 5; ++i) { p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[i].Descriptor = {cb[i], 0}; }
  p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX; p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  // Match the translator's bindless ABI: b4 contains per-stage descriptor
  // indices, and spaces 1/2/3 alias the same heap for 2D/3D/cube views.
  // Descriptors retain their existing lifetime (until the submission fence).
  D3D12_DESCRIPTOR_RANGE ranges[] = {
    {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1},
    {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, UINT_MAX, 0, 0, 0},
    {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0},
    {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 2, 0},
    {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 3, 0}};
  p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[5].DescriptorTable = {2, ranges};
  p[6].ParameterType = p[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  p[6].Descriptor = p[8].Descriptor = {4, 0};
  p[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  p[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
  p[7].ParameterType = p[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  p[7].DescriptorTable = {1, ranges + 2};
  p[9].DescriptorTable = {3, ranges + 3};
  D3D12_ROOT_SIGNATURE_DESC rd{10, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  Ptr<ID3DBlob> blob, errors;
  Check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "draw root serialization");
  const auto pso_dump = GetNativeSettings().pso_dump.Get();
  if (!pso_dump.empty()) {
    x360n::io::create_directories(pso_dump);
    x360n::io::ofstream out(std::filesystem::path(pso_dump) / "root.bin", std::ios::binary);
    out.write(static_cast<const char*>(blob->GetBufferPointer()), blob->GetBufferSize());
    Require(bool(out), "PSO root diagnostic write failed");
  }
  Check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_)), "draw root");
  pipeline_store_.SetRoot(blob->GetBufferPointer(), blob->GetBufferSize(), root_.Get());
  p[1].ShaderVisibility = p[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
  blob.Reset(); errors.Reset();
  Check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "domain root serialization");
  Check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_tess_)), "domain root");
  pipeline_store_.SetRoot(blob->GetBufferPointer(), blob->GetBufferSize(), root_tess_.Get());
  BeginGpuTimestamp();
  cmd_.ResetWorkTracking();
  if (NativeHybridColorEnabled()) hybrid_color_ = std::make_unique<D3D12HybridColor>(*this);
}
// Watches reference cache entries: retire them before the cache is destroyed.
D3D12Render::~D3D12Render() {
  // Submitted resources and pending guest publication outlive their fence,
  // even when the caller did not explicitly drain before teardown.
  try { Wait(serial_); PublishCompleted(); }
  catch (const std::exception& e) { REX_FATAL("Native D3D12: unsafe render teardown: {}", e.what()); }
  // Results still left on the GPU reach guest memory before the read watches lose their listener.
  if (lazy_pages_) try {
    auto lock = mirror_->Lock();
    while (!lazy_batches_.empty()) {
      const auto& write = lazy_batches_.front().writeback.writes().front();
      DeliverLazyLocked(write.address, write.length);
    }
  } catch (const std::exception& e) { REX_FATAL("Native D3D12: unsafe lazy resolve teardown: {}", e.what()); }
  lazy_listener_.Reset();
  if (stats_enabled_) try { CollectGpuTimestamps(); LogSubmissionStats(); } catch (const std::exception& e) {
    REXLOG_WARN("Native final submission stats unavailable: {}", e.what());
  }
  scaled_.Clear();
  if (g_info_queue == debug_.Get()) g_info_queue = nullptr;
  mirror_.reset(); if (event_) CloseHandle(event_);
}
void D3D12Render::BeginGpuTimestamp() {
  if (!stats_enabled_) return;
  if (!timestamps_) {
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, uint32_t(batches_.size() * 2), 0};
    Check(device_->CreateQueryHeap(&qd, IID_PPV_ARGS(&timestamps_)), "timestamp heap");
    timestamp_readback_ = Buffer(batches_.size() * 16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    Check(provider_.GetDirectQueue()->GetTimestampFrequency(&timestamp_frequency_), "timestamp frequency");
  }
  cmd_.EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, batch_index_ * 2);
}
void D3D12Render::EndGpuTimestamp() {
  if (!stats_enabled_) return;
  cmd_.EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, batch_index_ * 2 + 1);
  cmd_.ResolveQueryData(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, batch_index_ * 2, 2,
      timestamp_readback_.Get(), batch_index_ * 16);
  timestamp_serials_[batch_index_] = serial_ + 1;
}
void D3D12Render::CollectGpuTimestamps() {
  // Completed submissions in serial order: busy time inside each, idle gaps
  // between consecutive ones on the same direct queue.
  const uint64_t completed = fence_->GetCompletedValue();
  if (!timestamps_ || completed == UINT64_MAX) return;
  for (;;) {
    unsigned slot = unsigned(batches_.size());
    for (unsigned i = 0; i < batches_.size(); ++i)
      if (timestamp_serials_[i] && timestamp_serials_[i] <= completed &&
          (slot == batches_.size() || timestamp_serials_[i] < timestamp_serials_[slot])) slot = i;
    if (slot == batches_.size()) return;
    timestamp_serials_[slot] = 0;
    void* mapped; D3D12_RANGE range{size_t(slot) * 16, size_t(slot) * 16 + 16};
    Check(timestamp_readback_->Map(0, &range, &mapped), "map timestamps");
    uint64_t ticks[2]; std::memcpy(ticks, static_cast<const uint8_t*>(mapped) + range.Begin, sizeof(ticks));
    D3D12_RANGE none{}; timestamp_readback_->Unmap(0, &none);
    if (ticks[1] >= ticks[0]) gpu_busy_ticks_ += ticks[1] - ticks[0];
    if (gpu_last_end_ && ticks[0] >= gpu_last_end_) gpu_idle_ticks_ += ticks[0] - gpu_last_end_;
    gpu_last_end_ = ticks[1]; ++gpu_timed_;
  }
}
void D3D12Render::LogSubmissionStats() {
  if (hybrid_color_) hybrid_color_->LogStats();
  auto ms = [&](uint64_t ticks) { return timestamp_frequency_ ? double(ticks) * 1000.0 / double(timestamp_frequency_) : 0.0; };
  REXLOG_INFO("Native queue submissions={} asynchronous={} fence_waits={} fence_ms={} gpu_timed={} gpu_busy_ms={:.3f} gpu_idle_between_ms={:.3f} sampler_reuses={}",
      serial_, async_submissions_, fence_waits_, flush_wait_ns_ / 1000000, gpu_timed_, ms(gpu_busy_ticks_), ms(gpu_idle_ticks_), sampler_reuses_);
  if (lazy_pages_) {
    auto lock = mirror_->Lock();
    REXLOG_INFO("Native lazy resolve pending_batches={} pending_mb={} dropped_writes={} deliveries={} delivered_mb={} waits={} wait_ms={}",
        lazy_batches_.size(), lazy_bytes_ >> 20, lazy_dropped_, lazy_deliveries_.load(), lazy_delivered_bytes_.load() >> 20,
        lazy_waits_.load(), lazy_wait_ns_.load() / 1000000);
  }
  REXLOG_INFO("Native costs presents={} draws={} resolves={} empty_resolves={} overlap_flushes={} submits={} texture_uploads={} texture_bytes={} texture_ms={} resolve_ms={} flush_ms={} cache_hits={} (flush overlaps resolve)",
      present_count_, draw_count_, resolve_count_, empty_resolve_count_, overlap_flushes_, serial_, texture_uploads_, texture_upload_bytes_, texture_ns_ / 1000000,
      resolve_ns_ / 1000000, flush_ns_ / 1000000, texture_cache_hits_);
  REXLOG_INFO("Native draw costs draw_ms={} guest_upload_ms={} guest_upload_bytes={} gpu_texture_loads={} cpu_texture_loads={} flush_wait_ms={} (draw includes textures; uploads are mirror pages the CPU wrote)",
      draw_ns_ / 1000000, guest_upload_ns_ / 1000000, guest_upload_bytes_, gpu_texture_loads_, cpu_texture_loads_, flush_wait_ns_ / 1000000);
  REXLOG_INFO("Native texture views created={} reused={}", texture_views_, texture_view_reuses_);
  REXLOG_INFO("Native resident indices draws={} bytes={} normalized_indices={}",
      gpu_index_draws_, gpu_index_bytes_, normalized_indices_);
  for (unsigned root = 0; root < draw_constants_.size(); ++root)
    REXLOG_INFO("Native draw constants root={} uploads={} reuses={} bytes={}",
        root, constant_uploads_[root], constant_reuses_[root], constant_bytes_[root]);
  REXLOG_INFO("Native draw phases prepare_us={} memory_us={} indices_us={} bind_us={} issue_us={} normalized_indices={} (completed draw phases; inclusive of internal waits)",
      draw_prepare_ns_ / 1000, draw_memory_ns_ / 1000, draw_indices_ns_ / 1000,
      draw_bind_ns_ / 1000, draw_issue_ns_ / 1000, normalized_indices_);
  REXLOG_INFO("Native EDRAM barriers edram_barriers={} edram_layout_barriers={} draws={}",
      edram_barriers_, edram_layout_barriers_, draw_count_);
  std::string causes;
  for (unsigned i = 0; i < kFlushCauses; ++i) causes += std::format(" {}", flush_causes_[i]);
  REXLOG_INFO("Native flush causes (guest_sync present overlap capacity drain){}", causes);
}
void D3D12Render::EndFrame() {
  // Pinned clear_memory_page_state contract: CPU-uploaded pages are reloaded
  // on their next request after a frame, GPU-written pages stay resident.
  if (mirror_ && settings_.clear_memory_page_state.Get()) mirror_->InvalidateCpuPages();
}
void D3D12Render::CountPresent() {
  ++present_count_;
  if (!stats_enabled_) return;
  const auto now = std::chrono::steady_clock::now();
  if (last_present_.time_since_epoch().count()) frame_ms_.push_back(std::chrono::duration<float, std::milli>(now - last_present_).count());
  else window_start_ = now;
  last_present_ = now;
  const double window = std::chrono::duration<double>(now - window_start_).count();
  if (window < 5.0 || frame_ms_.empty()) return;
  // Interval statistics of guest presents in this window: average rate,
  // percentile frame times and 1% low (average rate of the slowest 1%).
  std::vector<float> sorted = frame_ms_;
  std::sort(sorted.begin(), sorted.end());
  auto pct = [&](double p) { return sorted[std::min(sorted.size() - 1, size_t(p * double(sorted.size())))]; };
  const size_t slow = std::max<size_t>(1, sorted.size() / 100);
  double slow_ms = 0; for (size_t i = sorted.size() - slow; i < sorted.size(); ++i) slow_ms += sorted[i];
  REXLOG_INFO("Native frame stats frames={} seconds={:.2f} fps={:.2f} p50_ms={:.2f} p95_ms={:.2f} p99_ms={:.2f} max_ms={:.2f} low1_fps={:.2f}",
      sorted.size(), window, double(sorted.size()) / window, pct(0.50), pct(0.95), pct(0.99), sorted.back(), 1000.0 * double(slow) / slow_ms);
  // pso_ms/pso_thread_cpu_ms sum the creations on pipeline workers (they
  // overlap each other and recording); pso_replay_ms is what submissions spent
  // binding pending pipelines (waiting for them) and replaying deferred commands.
  REXLOG_INFO("Native pipeline totals creations={} workers={} shader_ms={} pso_ms={} pso_thread_cpu_ms={} pso_replay_ms={} deferred_submissions={} draw_ms={} texture_ms={} upload_ms={} resolve_ms={} fence_ms={}",
      pipeline_creations_.load(), pipeline_workers_ ? pipeline_workers_->threads() : 0, shader_ns_ / 1000000,
      pipeline_ns_async_.load() / 1000000, pipeline_thread_ns_async_.load() / 1000000, pipeline_wait_ns_ / 1000000,
      pipeline_waits_, draw_ns_ / 1000000, texture_ns_ / 1000000,
      guest_upload_ns_ / 1000000, resolve_ns_ / 1000000, flush_wait_ns_ / 1000000);
  REXLOG_INFO("Native pipeline disk hits={} rejects={}", pipeline_disk_hits_.load(), pipeline_disk_rejects_.load());
  REXLOG_INFO("Native flush causes guest_sync={} (event={} packet={} wait={} buffer_end={} present={}) present={} overlap={} capacity={} drain={} eager={} wait_ms={} redundant_state_skipped={}",
      flush_causes_[kFlushGuestSync], sync_sources_[kGuestSyncEvent], sync_sources_[kGuestSyncPacket], sync_sources_[kGuestSyncWait], sync_sources_[kGuestSyncBufferEnd], sync_sources_[kGuestSyncPresent], flush_causes_[kFlushPresent], flush_causes_[kFlushOverlap], flush_causes_[kFlushCapacity], flush_causes_[kFlushDrain], flush_causes_[kFlushEager], flush_wait_ns_ / 1000000, cmd_.filtered());
  std::string opcodes;
  for (unsigned i = 0; i < 256; ++i) if (sync_opcodes_[i]) opcodes += std::format(" {:02X}:{}", i, sync_opcodes_[i]);
  REXLOG_INFO("Native guest sync opcodes{}", opcodes);
  REXLOG_INFO("Native overlap sites indices={} cpu_texture={} resolve_rect={} packet={} mirror_upload_bytes={}", overlap_sites_[kReadIndices], overlap_sites_[kReadCpuTexture], overlap_sites_[kReadResolveRect], overlap_sites_[kReadPacket], mirror_ ? mirror_->uploaded_bytes() : 0);
  frame_ms_.clear(); window_start_ = now;
}
void D3D12Render::ReplayCommands() {
  if (!cmd_.deferred()) return;
  // Replay binds each pending pipeline in recording order, waiting only for
  // pipelines these commands use; later compiles keep running.
  const auto start = std::chrono::steady_clock::now();
  cmd_.Replay();
  ++pipeline_waits_;
  pipeline_wait_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
}
// The GPU would otherwise wait for the next guest sync to receive work the
// CPU recorded long before (replay: GPU idle for most of the frame while
// recording). Submitting adds only a queue boundary: order, barriers and
// guest-visible syncs are unchanged, nothing waits here, and pipelines still
// being created are never forced (deferred commands keep the list open).
void D3D12Render::SubmitEarly() {
  if (!eager_threshold_ || recorded_work_ < eager_threshold_ || cmd_.deferred() || cmd_.empty()) return;
  // Submissions still executing; with depth 1 the next batch is queued behind
  // the running one, so the GPU does not run dry. Arena reuse never blocks:
  // the recycled arena belongs to the submission before the running one.
  const uint64_t completed = fence_->GetCompletedValue();
  Require(completed != UINT64_MAX, "render device removed");
  if (serial_ - std::min(completed, serial_) > eager_depth_) return;
  Flush(kFlushEager);
}
void D3D12Render::Flush(FlushCause cause) {
  if (cause == kFlushDrain) EndHybridColor();
  recorded_work_ = 0;
  if (cmd_.empty()) {
    // A guest resolve may have already submitted this frame. Do not submit
    // another list just for presentation, but a drain must still wait for
    // earlier submissions and publish their pending guest writes.
    if (cause == kFlushDrain || cause == kFlushOverlap || (cause == kFlushGuestSync && !lazy_))
      Wait(serial_);
    PublishCompleted();
    return;
  }
  Timer timer(stats_enabled_, flush_ns_);
  if (stats_enabled_) ++flush_causes_[cause];
  EndGpuTimestamp();
  ReplayCommands();
  Check(list_->Close(), "close"); ID3D12CommandList* lists[]{list_.Get()};
  provider_.GetDirectQueue()->ExecuteCommandLists(1, lists);
  Check(provider_.GetDirectQueue()->Signal(fence_.Get(), ++serial_), "signal");
  // Keep staging, epochs and scaled tickets with the submitted arena. CPU
  // publication waits only at an observable dependency or arena reuse; the
  // direct queue still orders GPU RAW/WAR/WAW on memory/EDRAM/textures.
  // native_lazy_resolve: a guest sync only submits; read watches publish the results.
  if (cause == kFlushDrain || cause == kFlushOverlap || (cause == kFlushGuestSync && !lazy_))
    Wait(serial_);
  else if (stats_enabled_) ++async_submissions_;
  Check(device_->GetDeviceRemovedReason(), "device status");
  if (debug_) {
    const auto messages = debug_->GetNumStoredMessagesAllowedByRetrievalFilter();
    for (uint64_t i = 0; i < messages; ++i) {
      SIZE_T bytes = 0; debug_->GetMessage(i, nullptr, &bytes);
      std::vector<uint8_t> storage(bytes);
      auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
      Check(debug_->GetMessage(i, message, &bytes), "debug message");
      if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR)
        throw std::runtime_error(std::string("Native D3D12 validation: ") + message->pDescription);
    }
    debug_->ClearStoredMessages();
  }
  RecycleBatch();
  if (stats_enabled_ && serial_ % 30 == 0) LogSubmissionStats();
}
void D3D12Render::PublishCompleted() {
  if (!pending_readback_batches_) return;
  const auto completed = fence_->GetCompletedValue();
  Require(completed != UINT64_MAX, "render device removed");
  for (;;) {
    RetiredBatch* batch = nullptr;
    for (auto& candidate : batches_)
      if (!candidate.writeback.empty() &&
          (!batch || candidate.serial < batch->serial)) batch = &candidate;
    if (!batch || batch->serial > completed) return;
    if (!batch->writeback.empty()) {
      void* mapped; D3D12_RANGE range{0, size_t(batch->readback_used)};
      Check(batch->readback->Map(0, &range, &mapped), "map resolve readback");
      batch->writeback.Complete([&](const GuestWriteback::Write& w) {
        mirror_->CopyReadbackToGuest(w.address, static_cast<const uint8_t*>(mapped) + w.offset,
                                     w.length, w.cpu_generations);
      });
      D3D12_RANGE none{}; batch->readback->Unmap(0, &none);
    }
    batch->readback_used = 0;
    --pending_readback_batches_;
  }
}
bool D3D12Render::GuestWritesOverlap(uint32_t address, uint32_t length) const {
  if (!length) return false;
  if (writeback_.Overlaps(address, length)) return true;
  for (const auto& batch : batches_) if (batch.writeback.Overlaps(address, length)) return true;
  return LazyPagesOverlap(address, length);
}
SampleCounts D3D12Render::FoldSampleCounts(const void* data) const {
  SampleCounts result{};
  const auto* words=static_cast<const uint32_t*>(data);
  for(unsigned i=0;i<SampleStorageBytes()/4;++i) result[i%result.size()]+=words[i];
  return result;
}
void D3D12Render::ResetSampleCounts(const SampleCounts& counts) {
  std::vector<uint32_t> words;
  if(striped_counts_) {
    words.resize(SampleStorageBytes()/4);
    std::copy(counts.begin(),counts.end(),words.begin());
  }
  const auto upload=Upload(striped_counts_?words.data():counts.data(),SampleStorageBytes());
  Transition(edram_.Get(),edram_state_,D3D12_RESOURCE_STATE_COPY_DEST);
  cmd_.CopyBufferRegion(edram_.Get(),edram_size_,upload.resource.Get(),upload.offset,SampleStorageBytes());
  Transition(edram_.Get(),edram_state_,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  edram_rov_layout_.reset();
}
SampleCounts D3D12Render::ReadSampleCounts(bool counting_after) {
  if (!sample_counts_readback_) {
    sample_counts_readback_ = Buffer(SampleStorageBytes(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    ResetSampleCounts(sample_counts_);
  }
  if (sample_counting_) {
    // The transition orders all preceding ROV atomics, including draws in
    // earlier recording arenas. The fence retires the copy before publication.
    Transition(edram_.Get(), edram_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd_.CopyBufferRegion(sample_counts_readback_.Get(), 0, edram_.Get(), edram_size_, SampleStorageBytes());
    Transition(edram_.Get(), edram_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    edram_rov_layout_.reset();
    Flush(kFlushGuestSync);
    Wait(serial_);  // Not waited by the guest sync with native_lazy_resolve.
    void* mapped = nullptr;
    const D3D12_RANGE range{0, SampleStorageBytes()}, none{};
    Check(sample_counts_readback_->Map(0, &range, &mapped), "map sample counts");
    sample_counts_=FoldSampleCounts(mapped);
    sample_counts_readback_->Unmap(0, &none);
  }
  sample_counting_ = counting_after;
  return sample_counts_;
}
EdramSnapshot D3D12Render::ReadEdram() {
  EndHybridColor();
  // The tail holds sample counters only once ReadSampleCounts initialized it;
  // until then counting is off and sample_counts_ is the authoritative copy.
  if (!sample_counts_readback_) ReadSampleCounts(false);
  const uint64_t bytes = edram_size_ + SampleStorageBytes();
  auto readback = Buffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
  // The transition orders every recorded ROV write before the copy.
  Transition(edram_.Get(), edram_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cmd_.CopyBufferRegion(readback.Get(), 0, edram_.Get(), 0, bytes);
  Transition(edram_.Get(), edram_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  edram_rov_layout_.reset();
  Flush(kFlushDrain);
  EdramSnapshot snapshot;
  snapshot.bytes.resize(size_t(edram_size_+sizeof(SampleCounts)));
  void* mapped = nullptr;
  const D3D12_RANGE range{0, size_t(bytes)}, none{};
  Check(readback->Map(0, &range, &mapped), "map EDRAM snapshot");
  std::memcpy(snapshot.bytes.data(), mapped, size_t(edram_size_));
  const auto counts=FoldSampleCounts(static_cast<const uint8_t*>(mapped)+edram_size_);
  std::memcpy(snapshot.bytes.data()+edram_size_,counts.data(),sizeof(counts));
  readback->Unmap(0, &none);
  snapshot.sample_counting = sample_counting_;
  return snapshot;
}
void D3D12Render::WriteEdram(const EdramSnapshot& snapshot) {
  EndHybridColor();
  const uint64_t bytes = edram_size_ + sizeof(SampleCounts);
  Require(snapshot.bytes.size() == bytes, "EDRAM snapshot size differs (resolution scale?)");
  if (!sample_counts_readback_)
    sample_counts_readback_ = Buffer(SampleStorageBytes(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
  const auto upload = Upload(snapshot.bytes.data(), size_t(bytes));
  Transition(edram_.Get(), edram_state_, D3D12_RESOURCE_STATE_COPY_DEST);
  cmd_.CopyBufferRegion(edram_.Get(), 0, upload.resource.Get(), upload.offset, bytes);
  Transition(edram_.Get(), edram_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  edram_rov_layout_.reset();
  std::memcpy(sample_counts_.data(), snapshot.bytes.data() + edram_size_, sizeof(SampleCounts));
  if(striped_counts_) ResetSampleCounts(sample_counts_);
  sample_counting_ = snapshot.sample_counting;
}
void D3D12Render::SetSampleCounts(const SampleCounts& counts, bool visibility_only) {
  if (!sample_counts_readback_) ReadSampleCounts(false);
  ResetSampleCounts(counts);
  sample_counts_ = counts;
  visibility_only_ = visibility_only;
}
void D3D12Render::Wait(uint64_t serial) {
  const auto completed = fence_->GetCompletedValue();
  Require(completed != UINT64_MAX, "render device removed");
  if (completed >= serial) return;
  Timer wait(stats_enabled_, flush_wait_ns_);
  if (stats_enabled_) ++fence_waits_;
  Check(fence_->SetEventOnCompletion(serial, event_), "fence completion");
  const DWORD limit = std::max<DWORD>(1000, GetNativeSettings().gpu_timeout_ms.Get());
  if (WaitForSingleObject(event_, limit) != WAIT_OBJECT_0)
    throw std::runtime_error(std::format("Native: render GPU timeout ({} ms, fence {} of {}){}", limit,
                                         fence_->GetCompletedValue(), serial, DebugLayerMessages()));
}
void D3D12Render::RecycleBatch() {
  auto& retired = batches_[batch_index_];
  Require(retired.writeback.empty(), "overwriting pending readback batch");
  retired.serial = serial_;
  if (lazy_ && !writeback_.empty()) AddLazy();
  retired.readback = std::move(readback_);
  retired.readback_size = std::exchange(readback_size_, 0);
  retired.readback_used = std::exchange(readback_used_, 0);
  std::swap(retired.writeback, writeback_);
  if (!retired.writeback.empty()) ++pending_readback_batches_;
  retired.allocator = std::move(allocator_);
  retired.views = std::move(views_); retired.samplers = std::move(samplers_);
  retired.transient = std::move(transient_);
  retired.uploads = std::move(upload_pages_); retired.scratch = std::move(scratch_);
  batch_index_ = (batch_index_ + 1) % batches_.size();
  auto& next = batches_[batch_index_];
  Wait(next.serial);
  PublishCompleted();
  if (stats_enabled_) CollectGpuTimestamps();
  allocator_ = std::move(next.allocator);
  views_ = std::move(next.views); samplers_ = std::move(next.samplers);
  transient_ = std::move(next.transient);
  upload_pages_ = std::move(next.uploads); scratch_ = std::move(next.scratch);
  Require(next.writeback.empty(), "reusing pending readback batch");
  readback_ = std::move(next.readback);
  readback_size_ = std::exchange(next.readback_size, 0);
  next.serial = 0;
  transient_.clear(); view_count_ = sampler_count_ = 0;
  arena_samplers_.clear();
  arena_texture_views_.clear();
  // Addresses refer to the retired arena, even if another arena happens to
  // contain equal bytes. Never retain them after changing the upload pages.
  for (auto& constants : draw_constants_) constants.address = 0;
  arena_memory_tables_.fill(UINT32_MAX);
  for (auto& s : scratch_) s.used = 0;
  uint64_t retained = 0;
  for (auto& page : upload_pages_) { page.used = 0; retained += page.size; }
  if (retained > 64 * 1024 * 1024) upload_pages_.clear();
  upload_page_index_ = 0;
  if (allocator_) Check(allocator_->Reset(), "reset allocator");
  else Check(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)), "batch allocator");
  if (!views_) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    Check(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views_)), "batch views");
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER; hd.NumDescriptors = 2048;
    Check(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&samplers_)), "batch samplers");
  }
  Check(list_->Reset(allocator_.Get(), nullptr), "reset list");
  BeginGpuTimestamp();
  cmd_.ResetWorkTracking();
}
void D3D12Render::SyncGuestRead(uint32_t address, uint64_t length, ReadSite site) {
  const auto extent = uint32_t(std::min<uint64_t>(length, GuestMemoryMirror::kSize));
  if (!GuestWritesOverlap(address, extent)) return;
  if (stats_enabled_) { ++overlap_flushes_; ++overlap_sites_[site]; }
  if (writeback_.Overlaps(address, extent)) Flush(kFlushCapacity);
  uint64_t serial = 0;
  for (const auto& batch : batches_)
    if (batch.writeback.Overlaps(address, extent)) serial = std::max(serial, batch.serial);
  if (serial) { Wait(serial); PublishCompleted(); }
  DeliverGuestWrites(address, extent);
}
void D3D12Render::ReserveReadback(uint64_t bytes) {
  if (!bytes) return;
  if (readback_used_ + bytes > readback_size_) {
    // Only an old, nonempty allocation can be referenced by recorded work.
    if (readback_used_) Flush(kFlushCapacity);
    if (bytes > readback_size_) {
      readback_size_ = std::max(bytes, 16ull * 1024 * 1024);
      readback_.Reset();
      if (lazy_pages_) {  // A buffer whose lazy results were all delivered or superseded.
        auto lock = mirror_->Lock();
        const auto free = std::ranges::find_if(free_readbacks_, [&](const auto& b) { return b.second >= readback_size_; });
        if (free != free_readbacks_.end()) {
          readback_ = std::move(free->first); readback_size_ = free->second;
          free_readbacks_.erase(free);
        }
      }
      if (!readback_) readback_ = Buffer(readback_size_, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    }
  }
}
void D3D12Render::QueueGuestWrite(uint32_t address, uint32_t length, const std::vector<uint64_t>* snapshot_epochs) {
  if (!length) return;
  const uint64_t slot = (uint64_t(length) + 255) & ~uint64_t(255);
  Require(uint64_t(address) + length <= GuestMemoryMirror::kSize && readback_used_ + slot <= readback_size_,
          "GPU writeback not reserved or outside guest physical memory");
  // Make the GPU mirror authoritative and retire texture aliases immediately.
  // The COPY_SOURCE transition also orders UAV stores from the draw/resolve.
  std::vector<uint64_t> cpu_generations;
  mirror_->RangeWrittenByGpu(address, length, &cpu_generations, snapshot_epochs ? std::span<const uint64_t>(*snapshot_epochs) : std::span<const uint64_t>());
  Transition(memory_.Get(), memory_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  cmd_.CopyBufferRegion(readback_.Get(), readback_used_, memory_.Get(), address, length);
  writeback_.Add(address, length, readback_used_, std::move(cpu_generations));
  readback_used_ += slot;
}
// Pending lazy readback buffers above this are copied out, oldest first.
constexpr uint64_t kLazyBytes = 256ull << 20;
// Freed lazy readback buffers kept for reuse: a new 16 MB readback heap costs milliseconds.
constexpr size_t kFreeReadbacks = 16;
// Takes the just submitted writes and their readback buffer. An older pending write inside a newer
// one is dropped: the newer bytes land over it, and a page the CPU wrote between them is skipped
// for both (its epoch only grows).
void D3D12Render::AddLazy() {
  const uint32_t page = mirror_->page_size();
  std::vector<rex::PhysicalRange> reads;
  {
    auto lock = mirror_->Lock();
    for (auto batch = lazy_batches_.begin(); batch != lazy_batches_.end();) {
      batch->writeback.TakeIf([&](const GuestWriteback::Write& old) {
        const bool covered = std::ranges::any_of(writeback_.writes(), [&](const GuestWriteback::Write& w) {
          return w.address <= old.address && uint64_t(w.address) + w.length >= uint64_t(old.address) + old.length;
        });
        lazy_dropped_ += covered;
        return covered;
      });
      if (!batch->writeback.empty()) { ++batch; continue; }
      lazy_bytes_ -= batch->size;
      // Its copy may still execute: pooled buffers are only reused by later submissions.
      if (free_readbacks_.size() < kFreeReadbacks) free_readbacks_.emplace_back(std::move(batch->readback), batch->size);
      else transient_.push_back(std::move(batch->readback));
      batch = lazy_batches_.erase(batch);
    }
    // Bounded host memory: copy out the oldest results before holding more.
    while (lazy_bytes_ + readback_size_ > kLazyBytes && !lazy_batches_.empty()) {
      const auto& write = lazy_batches_.front().writeback.writes().front();
      DeliverLazyLocked(write.address, write.length);
    }
    for (const auto& w : writeback_.writes()) {
      for (uint32_t p = w.address / page, last = (w.address + w.length - 1) / page; p <= last; ++p)
        lazy_pages_[p / 64].fetch_or(uint64_t(1) << (p % 64), std::memory_order_relaxed);
      reads.push_back({w.address, w.length});
    }
    lazy_bytes_ += readback_size_;
    lazy_batches_.push_back({serial_, std::move(readback_), std::exchange(readback_size_, 0), std::exchange(writeback_, {})});
    readback_used_ = 0;
  }
  // The guest observes this sync only after the packet that caused it: the pages are watched by then.
  for (const auto& range : reads) watch_.WatchPhysicalReads(range);
}
bool D3D12Render::LazyPagesOverlap(uint32_t address, uint32_t length) const {
  if (!lazy_pages_ || !length || address >= GuestMemoryMirror::kSize) return false;
  const uint32_t page = mirror_->page_size();
  const uint32_t last = uint32_t(std::min<uint64_t>(uint64_t(address) + length, GuestMemoryMirror::kSize) - 1) / page;
  for (uint32_t p = address / page; p <= last; ++p)
    if ((lazy_pages_[p / 64].load(std::memory_order_acquire) >> (p % 64)) & 1) return true;
  return false;
}
rex::PhysicalRange D3D12Render::DeliverLazyLocked(uint32_t address, uint32_t length) {
  const uint64_t page = mirror_->page_size();
  uint64_t first = address / page * page, end = (uint64_t(address) + std::max(length, 1u) + page - 1) / page * page;
  bool pending = false;
  // Pages a delivered write touches lose their watch, so every write on them goes too.
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto& batch : lazy_batches_)
      for (const auto& w : batch.writeback.writes()) {
        const uint64_t w_first = w.address / page * page, w_end = (uint64_t(w.address) + w.length + page - 1) / page * page;
        if (w_first >= end || w_end <= first) continue;
        pending = true;
        if (w_first < first || w_end > end) { first = std::min(first, w_first); end = std::max(end, w_end); grew = true; }
      }
  }
  if (!pending) return {};
  for (auto batch = lazy_batches_.begin(); batch != lazy_batches_.end();) {
    if (!batch->writeback.Overlaps(uint32_t(first), uint32_t(end - first))) { ++batch; continue; }
    const uint64_t completed = fence_->GetCompletedValue();
    Require(completed != UINT64_MAX, "render device removed");
    if (completed < batch->serial) {
      // Not the shared event_: this may run on the thread of a CPU access.
      const auto start = std::chrono::steady_clock::now();
      Check(fence_->SetEventOnCompletion(batch->serial, nullptr), "lazy resolve fence");
      if (stats_enabled_) {
        ++lazy_waits_;
        lazy_wait_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
      }
    }
    void* mapped = nullptr; const D3D12_RANGE range{0, size_t(batch->size)}, none{};
    Check(batch->readback->Map(0, &range, &mapped), "map lazy resolve readback");
    batch->writeback.TakeIf([&](const GuestWriteback::Write& w) {
      if (w.address >= end || uint64_t(w.address) + w.length <= first) return false;
      mirror_->CopyReadbackToGuestLocked(w.address, static_cast<const uint8_t*>(mapped) + w.offset, w.length, w.cpu_generations);
      if (stats_enabled_) lazy_delivered_bytes_ += w.length;
      return true;
    });
    batch->readback->Unmap(0, &none);
    if (!batch->writeback.empty()) { ++batch; continue; }
    lazy_bytes_ -= batch->size;
    if (free_readbacks_.size() < kFreeReadbacks) free_readbacks_.emplace_back(std::move(batch->readback), batch->size);
    batch = lazy_batches_.erase(batch);
  }
  for (uint64_t p = first / page; p < end / page; ++p)
    lazy_pages_[p / 64].fetch_and(~(uint64_t(1) << (p % 64)), std::memory_order_release);
  if (stats_enabled_) ++lazy_deliveries_;
  return {uint32_t(first), uint32_t(end - first)};
}
// A CPU access to a watched page, on its own thread under the SDK watch lock (the mirror lock).
rex::PhysicalRange D3D12Render::OnPhysicalRead(rex::PhysicalRange range) {
  try { return DeliverLazyLocked(range.address, range.length); }
  catch (const std::exception& e) { REXLOG_ERROR("Native lazy resolve delivery failed: {}", e.what()); return {}; }
}
void D3D12Render::DeliverGuestWrites(uint32_t address, uint32_t length) {
  if (!LazyPagesOverlap(address, length)) return;
  auto lock = mirror_->Lock();
  DeliverLazyLocked(address, length);
}
GuestMemoryMirror& D3D12Render::Mirror(rex::IPhysicalMemory& memory) {
  guest_memory_ = &memory;
  if (!mirror_) {
    mirror_ = std::make_unique<GuestMemoryMirror>(memory, watch_, [this](uint32_t a, uint32_t n) { UploadGuest(a, n); });
    if (lazy_) {
      lazy_pages_ = std::make_unique<std::atomic<uint64_t>[]>((GuestMemoryMirror::kSize / mirror_->page_size() + 63) / 64);
      lazy_listener_ = watch_.AddReadListener(*this);
    }
  }
  scaled_.Attach(*mirror_);
  return *mirror_;
}
void D3D12Render::UploadGuest(uint32_t address, uint32_t bytes) {
  Timer timer(stats_enabled_, guest_upload_ns_);
  Require(uint64_t(address) + bytes <= 0x20000000, "guest upload bounds");
  if (!bytes) return;
  // Only pages the CPU wrote since they were valid: never the GPU-written
  // pages of a pending resolve, which stay valid in the mirror.
  if (stats_enabled_) guest_upload_bytes_ += bytes;
  auto data = Upload(guest_memory_->GetReadOnlyPhysicalSpan({address, bytes}).value().data(), bytes);
  Transition(memory_.Get(), memory_state_, D3D12_RESOURCE_STATE_COPY_DEST);
  cmd_.CopyBufferRegion(memory_.Get(), address, data.resource.Get(), data.offset, bytes);
}
}
