#pragma once
#include <gpu/xenos/xenos_settings.h>
#include "../quality/settings.h"
#include "../textures/texture_load.h"
#include "../textures/texture_key.h"
#include "../memory/scaled_resolve.h"
#include "vulkan_core.h"
#include "vulkan_shader_cache.h"
#include "vulkan_commands.h"
#include "vulkan_buffer_access.h"
#include "../pipeline/pipeline_workers.h"
#include "../commands/tessellation.h"
#include "../memory/guest_memory_mirror.h"
#include "../memory/guest_writeback.h"
#include "../memory/lazy_guest_writes.h"
#include "../commands/scanout_backend.h"
#include <gpu/xenos/draw_state.h>
#include <gpu/xenos/host/vulkan/vulkan_provider.h>
#include <unordered_map>
#include <map>
#include <optional>
#include <future>
#include <memory>
#include <atomic>

namespace x360n::native {
namespace draw_util = rex::gpu::draw_state;
// Native's Vulkan command recording and memory domain. The shared SDK types
// below describe guest registers and shader semantics, never execute Xenos.
class VulkanRender {
  const rex::gpu::XenosSettings& settings_;
  uint32_t forced_filtering_mask_ = 0;
  TextureFetchConstants texture_fetch_constants_;
  rex::IPhysicalWriteWatch& watch_;
  const NativeQualitySettings quality_ = GetNativeQualitySettings();
  const uint32_t scale_x_ = quality_.scale_x, scale_y_ = quality_.scale_y;
  const uint32_t edram_tile_count_ = settings_.GetEDRAMTileCount();
  const uint64_t edram_size_ = uint64_t(edram_tile_count_) * rex::xenos::kEDRAMTileSizeBytes * scale_x_ * scale_y_;
 public:
  explicit VulkanRender(rex::gpu::vulkan::VulkanProvider&, const rex::gpu::XenosSettings&, rex::IPhysicalWriteWatch&);
  ~VulkanRender();
  VulkanRender(const VulkanRender&) = delete;
  VulkanRender& operator=(const VulkanRender&) = delete;
  rex::gpu::Shader* LoadShader(rex::xenos::ShaderType, const uint32_t*, uint32_t);
  void Draw(const rex::xenos::RegisterFile&, rex::IPhysicalMemory&, rex::gpu::Shader*,
      rex::gpu::Shader*, rex::xenos::PrimitiveType, uint32_t, const DrawIndices*, DrawPurpose = DrawPurpose::kGuest);
  // With resolution scale, a front buffer holding scaled resolve data is
  // recorded as a linear scaled surface (output describes it, readable by
  // later fragment shaders on the queue); otherwise VK_NULL_HANDLE and the 1x
  // guest bytes are presented. Call before the presenting submission (Flush).
  VkBuffer PrepareScanout(const ScanoutTexture& input, ScanoutTexture& output);
  void Resolve(const rex::xenos::RegisterFile&, rex::IPhysicalMemory&);
  SampleCounts ReadSampleCounts(bool counting_after);
  void SetSampleCounts(const SampleCounts&, bool visibility_only);
  void SetPipelineDirectory(const std::filesystem::path&);
  void CompleteGuestWrites(GuestSync, uint32_t);
  void SyncGuestRead(uint32_t address, uint32_t length, uint32_t);
  // native_lazy_resolve results on the range reach guest memory now, as a CPU access would.
  void DeliverGuestWrites(uint32_t address, uint32_t length);
  void Flush(bool wait);
  // Frame capture/replay: EDRAM + sample counter tail after all submitted work.
  EdramSnapshot ReadEdram();
  void WriteEdram(const EdramSnapshot&);
  void EndFrame();
 private:
  using Device = rex::gpu::vulkan::VulkanDevice;
  using PendingPipeline = std::shared_future<VkPipeline>;
  void Destroy();
  void SavePipelineCache();
  void Begin();
  void EndRendering();
  void PublishCompleted();
  bool HasGuestWrites() const;
  bool GuestWritesOverlap(uint32_t address, uint32_t length) const;
  void ReserveReadback(uint64_t bytes);
  struct UploadSlice { VkBuffer buffer; VkDeviceSize offset; std::byte* mapped; };
  UploadSlice Upload(const void*, VkDeviceSize size, VkDeviceSize alignment = 16);
  VkDescriptorPool CreateDescriptorPool();
  VkDescriptorSet AllocateDescriptors(VkDescriptorSetLayout);
  PendingPipeline ComputePipeline(VkPipelineLayout, std::span<const uint32_t>);
  GuestMemoryMirror& Mirror(rex::IPhysicalMemory&);
  void UploadGuest(uint32_t address, uint32_t length);
  using BufferAccess = VulkanBufferAccess;
  void UseBuffer(VkBuffer, BufferAccess&, VkPipelineStageFlags, VkAccessFlags, bool force = false);
  struct TextureResource;
  struct TextureEntry {
    std::shared_ptr<TextureResource> resource;
    // Only the invalidation bit crosses threads; watch handles stay locked.
    alignas(std::atomic_ref<bool>::required_alignment) bool outdated = true;
    uint64_t last_use = 0;
    GuestMemoryMirror::WatchHandle watches[2]{};
  };
  static void TextureWatch(void*, void*, uint64_t, bool);
  void Unwatch(TextureEntry&);
  VkDescriptorSetLayout TextureLayout(rex::gpu::SPIRVShader*);
  VkDescriptorSet BindTextures(const rex::xenos::RegisterFile&, rex::IPhysicalMemory&,
                               rex::gpu::SPIRVShader*, uint64_t uses_before_draw);
  void SyncTextureReads(const rex::xenos::RegisterFile&, rex::gpu::SPIRVShader*);
  void DestroyTextures();
  void InitializeDraw();
  void DestroyDraw();
  // The layout is created at once; the pipeline by pipeline_workers_ and bound
  // through cmd_ while it may still be compiling (see VulkanCommands).
  struct DrawPipeline { VkPipelineLayout layout = VK_NULL_HANDLE; std::shared_future<VkPipeline> pipeline; };
  DrawPipeline& Pipeline(rex::gpu::SPIRVShader*, rex::gpu::SPIRVShader*, VkShaderModule,
      VkShaderModule, VkPrimitiveTopology, VkSampleCountFlagBits, VkCullModeFlags, VkFrontFace,
      bool clamp, bool restart, bool discard, const Tessellation&, VkPolygonMode fill, uint32_t point_key);
  const Device& device_;
  VulkanSubmissionRing submissions_;
  VkCommandBuffer commands_ = VK_NULL_HANDLE;
  // Every command of commands_ is recorded through cmd_.
  VulkanCommands cmd_{device_.GetFunctions()};
  std::unique_ptr<PipelineWorkers> pipeline_workers_;
  bool rendering_ = false;
  struct UploadPage { std::unique_ptr<VulkanBuffer> buffer; VkDeviceSize used = 0; VkDescriptorSet load_set = VK_NULL_HANDLE; };
  struct Arena {
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> extra_descriptor_pools;
    size_t descriptor_pool_index = 0;
    uint32_t descriptor_pool_sets = 0;
    uint32_t descriptor_count = 0;
    uint32_t image_descriptors = 0, sampler_descriptors = 0;
    std::vector<UploadPage> uploads;
    size_t upload_index = 0;
    // GPU texture loads: untiled scratch pages and the guest-memory source set,
    // valid until this slot's fence, like the descriptor pool they come from.
    std::vector<UploadPage> load_scratch;
    VkDescriptorSet guest_load_set = VK_NULL_HANDLE;
    // Small storage-range devices use immutable aligned windows instead of a
    // descriptor spanning all 512 MiB of guest memory (or an oversized scratch).
    std::map<std::array<uint64_t, 3>, VkDescriptorSet> load_range_sets;
    // The guest/EDRAM buffers and their extents do not change between draws.
    // This immutable set has the same fence lifetime as its descriptor pool.
    VkDescriptorSet draw_memory_set = VK_NULL_HANDLE;
    struct TextureSet {
      VkDescriptorSet set = VK_NULL_HANDLE;
      std::vector<VkDescriptorImageInfo> bindings;
    };
    std::unordered_map<VkDescriptorSetLayout, TextureSet> texture_sets;
    // Staging, offsets, CPU epochs and scaled tickets belong to this serial.
    // Retire publication before resetting descriptors or reusing these bytes.
    uint64_t serial = 0, readback_used = 0;
    std::unique_ptr<VulkanBuffer> readback;
    GuestWriteback writeback;
  };
  // Records the shared SDK load shader into scratch, then copies every level
  // and slice into image (TRANSFER_DST layout), as Native D3D12 does.
  // scaled: guest base/mip ranges read from GPU-resident scaled memory.
  struct ScaledSource { uint32_t base, base_bytes, mip, mip_bytes; };
  void LoadTextureGpu(const TextureLoadPlan&, VkImage, uint32_t levels, uint32_t block_bytes,
                      uint32_t block_width, VkExtent3D extent, const ScaledSource* scaled = nullptr);
  VkPipelineLayout load_layout_ = VK_NULL_HANDLE;
  std::array<PendingPipeline, 7> load_pipelines_{}, load_pipelines_scaled_{};
  // GPU-resident scaled resolve memory (vulkan_scaled.cpp): guest address *
  // scale area in one buffer, sparse-bound on first use as in the pinned
  // VulkanTextureCache, or fully allocated without sparse residency.
  // Returns the descriptor range of [start, start + length) after ordering
  // earlier accesses before (stage, access).
  VkDescriptorBufferInfo UseScaled(uint32_t start, uint64_t length, VkPipelineStageFlags, VkAccessFlags);
  // As D3D12Render::ReplicateScaled.
  void ReplicateScaled(uint32_t start, uint32_t length, unsigned pixel_log2, bool mark);
  VkDescriptorSet StorageSet(const VkDescriptorBufferInfo&);
  void DestroyScaled();
  VkBuffer scaled_buffer_ = VK_NULL_HANDLE;
  std::vector<VkDeviceMemory> scaled_memory_;
  std::vector<bool> scaled_bound_;
  uint32_t scaled_granularity_log2_ = 0, scaled_memory_type_ = 0;
  bool scaled_sparse_ = false;
  BufferAccess scaled_access_;
  PendingPipeline replicate_pipeline_, scaled_scanout_pipeline_;
  std::shared_ptr<VulkanBuffer> scanout_buffer_;
  std::vector<std::shared_ptr<VulkanBuffer>> retired_scanout_buffers_;
  BufferAccess scanout_access_;
  std::array<Arena, VulkanSubmissionRing::kSlots> arenas_;
  std::unique_ptr<VulkanBuffer> guest_buffer_, edram_buffer_;
  VulkanBuffer* readback_ = nullptr; // Borrowed from the current arena.
  BufferAccess guest_access_, edram_access_;
  std::unique_ptr<GuestMemoryMirror> mirror_;
  ScaledResolveCache scaled_{scale_x_, scale_y_};
  uint32_t textures_resolution_scaled_ = 0;
  rex::IPhysicalMemory* memory_ = nullptr;
  GuestWriteback writeback_;
  size_t pending_readback_batches_ = 0;
  uint64_t readback_used_ = 0;
  // Deferred writeback (native_lazy_resolve), never while capturing (LazyGuestWrites).
  const bool lazy_ = GetNativeSettings().lazy_resolve.Get() && GetNativeSettings().capture.Get().empty();
  std::unique_ptr<LazyGuestWrites> lazy_writes_;
  // Guarded by the mirror lock: lazy readbacks no write needs, each with the fence queued after
  // its submission; once that signals, the buffer and the reset fence are reused.
  std::vector<std::pair<std::unique_ptr<VulkanBuffer>, VkFence>> lazy_retired_;
  std::vector<std::unique_ptr<VulkanBuffer>> free_readbacks_;
  std::vector<VkFence> lazy_fences_;
  void AddLazy(Arena&);
  void RecycleLazyLocked();
  std::unique_ptr<VulkanBuffer> TakeReadback(VkDeviceSize bytes);
  VkDescriptorSetLayout storage_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout copy_layout_ = VK_NULL_HANDLE, clear_layout_ = VK_NULL_HANDLE;
  VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
  std::filesystem::path pipeline_file_;
  std::array<PendingPipeline, size_t(rex::gpu::draw_state::ResolveCopyShaderIndex::kCount)> copy_pipelines_{};
  VkPipelineLayout downscale_layout_ = VK_NULL_HANDLE;
  PendingPipeline downscale_pipeline_;
  std::array<PendingPipeline, 2> clear_pipelines_{};
  using TextureKey = std::array<uint32_t, 12>;
  std::unordered_map<TextureKey, TextureEntry, TextureKeyHash> textures_;
  uint64_t texture_use_ = 0, texture_bytes_ = 0;
  using SamplerKey = std::array<uint32_t, 11>;
  std::unordered_map<SamplerKey, VkSampler, TextureKeyHash> samplers_;
  std::unordered_map<const rex::gpu::SPIRVShader*, VkDescriptorSetLayout> texture_layouts_;
  std::array<std::shared_ptr<TextureResource>, 3> null_textures_;
  std::unique_ptr<VulkanShaderCache> shaders_;
  std::unordered_map<const rex::gpu::Shader*, bool> memexport_addresses_known_;
  VkDescriptorSetLayout memory_layout_ = VK_NULL_HANDLE, constants_layout_ = VK_NULL_HANDLE;
  VkRenderPass draw_pass_ = VK_NULL_HANDLE;
  VkFramebuffer draw_framebuffer_ = VK_NULL_HANDLE;
  VkExtent2D draw_extent_{};
  std::array<VkShaderModule, 3> depth_only_{};
  bool counting_samples_ = false;
  // Early submission: work recorded since the last submission and the
  // threshold (draws and resolves, one each).
  const uint32_t eager_threshold_ = NativeEagerSubmitWork();
  const uint32_t eager_depth_ = NativeEagerSubmitDepth();
  uint32_t recorded_work_ = 0;
  void SubmitEarly();
  // Host copy of the sample counter tail (ReadSampleCounts), never shared.
  std::unique_ptr<VulkanBuffer> sample_counts_readback_;
  bool visibility_only_ = false;
  std::unordered_map<std::string, DrawPipeline> draw_pipelines_;
  std::map<uint32_t, VkShaderModule> tessellation_modules_;
  std::optional<std::array<uint32_t, 22>> edram_draw_layout_;
  // Per-draw constant buffers of the current arena, as D3D12Render's
  // DrawConstants: a buffer whose final packed bytes equal the previous
  // draw's reuses that upload, and when all of them do, the descriptor set is
  // reused too (no upload, allocation or descriptor write). Cleared with the
  // arena (Begin), which recycles both the upload pages and the descriptor pool.
  struct DrawConstant { std::vector<uint8_t> bytes; VkDescriptorBufferInfo info{}; bool valid = false; };
  std::array<DrawConstant, 5> draw_constants_;
  VkDescriptorSet draw_constants_set_ = VK_NULL_HANDLE;
};
}
