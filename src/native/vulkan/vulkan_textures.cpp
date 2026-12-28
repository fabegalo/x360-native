#include "vulkan_render.h"
#include "vulkan_storage_buffer_range.h"
#include "../quality/settings.h"
#include "../textures/texture_load.h"
#include "../textures/texture.h"
#include <rex/xenos/texture.h>
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_8bpb_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_16bpb_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_32bpb_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_64bpb_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_128bpb_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_32_float_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_depth_float_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_8bpb_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_16bpb_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_32bpb_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_64bpb_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_128bpb_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_32_float_scaled_cs.h"
#include "gpu/xenos/shaders/vulkan_spirv/texture_load_depth_float_scaled_cs.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace x360n::native {
using namespace rex::gpu;
using rex::xenos::RegisterFile;
namespace xenos = rex::xenos;
using namespace rex::xenos;
namespace {
struct Format { VkFormat vk; DXGI_FORMAT conversion; uint32_t bytes, block, components; };
Format TextureFormatFor(const TextureFetch& fetch, bool sign) {
  const auto format = GetBaseFormat(fetch.format);
  if (ExpandedTextureBlock(format)) return {VK_FORMAT_R32G32B32A32_SFLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1, 4};
  // Host texels stay normalized; the shared shader restores guest integer units.
  if (const auto components = ExpandedTextureComponents(format, false))
    return {VK_FORMAT_R32G32B32A32_SFLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1, components};
  switch (format) {
    case TextureFormat::k_2_10_10_10: return sign
        ? Format{VK_FORMAT_R32G32B32A32_SFLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1, 4}
        : Format{VK_FORMAT_A2B10G10R10_UNORM_PACK32, DXGI_FORMAT_R10G10B10A2_UNORM, 4, 1, 4};
    case TextureFormat::k_4_4_4_4: return sign
        ? Format{VK_FORMAT_R32G32B32A32_SFLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1, 4}
        : Format{VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 4};
    case TextureFormat::k_8: return {sign ? VK_FORMAT_R8_SNORM : VK_FORMAT_R8_UNORM,
        sign ? DXGI_FORMAT_R8_SNORM : DXGI_FORMAT_R8_UNORM, 1, 1, 1};
    case TextureFormat::k_8_8: return {sign ? VK_FORMAT_R8G8_SNORM : VK_FORMAT_R8G8_UNORM,
        sign ? DXGI_FORMAT_R8G8_SNORM : DXGI_FORMAT_R8G8_UNORM, 2, 1, 2};
    case TextureFormat::k_8_8_8_8: return {sign ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_R8G8B8A8_UNORM,
        sign ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 4};
    case TextureFormat::k_16: return {sign ? VK_FORMAT_R16_SNORM : VK_FORMAT_R16_UNORM,
        sign ? DXGI_FORMAT_R16_SNORM : DXGI_FORMAT_R16_UNORM, 2, 1, 1};
    case TextureFormat::k_16_16: return {sign ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_UNORM,
        sign ? DXGI_FORMAT_R16G16_SNORM : DXGI_FORMAT_R16G16_UNORM, 4, 1, 2};
    case TextureFormat::k_16_16_16_16: return {sign ? VK_FORMAT_R16G16B16A16_SNORM : VK_FORMAT_R16G16B16A16_UNORM,
        sign ? DXGI_FORMAT_R16G16B16A16_SNORM : DXGI_FORMAT_R16G16B16A16_UNORM, 8, 1, 4};
    case TextureFormat::k_16_FLOAT: return {VK_FORMAT_R16_SFLOAT, DXGI_FORMAT_R16_FLOAT, 2, 1, 1};
    case TextureFormat::k_16_16_FLOAT: return {VK_FORMAT_R16G16_SFLOAT, DXGI_FORMAT_R16G16_FLOAT, 4, 1, 2};
    case TextureFormat::k_16_16_16_16_FLOAT: return {VK_FORMAT_R16G16B16A16_SFLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 1, 4};
    case TextureFormat::k_24_8: case TextureFormat::k_24_8_FLOAT:
    case TextureFormat::k_32_FLOAT: return {VK_FORMAT_R32_SFLOAT, DXGI_FORMAT_R32_FLOAT, 4, 1, 1};
    case TextureFormat::k_32_32_FLOAT: return {VK_FORMAT_R32G32_SFLOAT, DXGI_FORMAT_R32G32_FLOAT, 8, 1, 2};
    case TextureFormat::k_32_32_32_32_FLOAT: return {VK_FORMAT_R32G32B32A32_SFLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, 16, 1, 4};
    case TextureFormat::k_DXT1: case TextureFormat::k_DXT2_3: case TextureFormat::k_DXT4_5:
    case TextureFormat::k_DXT5A: case TextureFormat::k_DXN:
      if (sign) throw std::runtime_error("Native Vulkan: signed compressed texture is not implemented");
      if (format == TextureFormat::k_DXT1) return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, DXGI_FORMAT_BC1_UNORM, 8, 4, 4};
      if (format == TextureFormat::k_DXT2_3) return {VK_FORMAT_BC2_UNORM_BLOCK, DXGI_FORMAT_BC2_UNORM, 16, 4, 4};
      if (format == TextureFormat::k_DXT4_5) return {VK_FORMAT_BC3_UNORM_BLOCK, DXGI_FORMAT_BC3_UNORM, 16, 4, 4};
      if (format == TextureFormat::k_DXT5A) return {VK_FORMAT_BC4_UNORM_BLOCK, DXGI_FORMAT_BC4_UNORM, 8, 4, 1};
      return {VK_FORMAT_BC5_UNORM_BLOCK, DXGI_FORMAT_BC5_UNORM, 16, 4, 2};
    default: throw std::runtime_error("Native Vulkan: texture format " + std::to_string(uint32_t(format)) + " is not implemented");
  }
}
VkSamplerAddressMode AddressMode(ClampMode mode, bool mirror_clamp) {
  switch (mode) {
    case ClampMode::kRepeat: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case ClampMode::kMirroredRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case ClampMode::kClampToEdge: case ClampMode::kClampToHalfway: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case ClampMode::kClampToBorder: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case ClampMode::kMirrorClampToEdge: case ClampMode::kMirrorClampToHalfway: case ClampMode::kMirrorClampToBorder:
      if (!mirror_clamp) throw std::runtime_error("Native Vulkan: host lacks mirror-clamp sampler support");
      return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: throw std::runtime_error("Native Vulkan: invalid sampler address mode");
  }
}
VkDeviceSize LoadSourceExtent(const LoadConstants& c, uint32_t block_bytes, uint32_t element_log2) {
  // Every invocation reads a full X run, including the unused texels at the
  // right edge. This matters for 3D's exact tiled bound as well as linear rows.
  const uint32_t run_blocks = block_bytes == 1 ? 16 : 32 / block_bytes;
  const uint32_t width = (c.size_blocks[0] + run_blocks - 1) / run_blocks * run_blocks;
  VkDeviceSize size;
  if (c.is_tiled_3d_endian_scale & 1) {
    const uint32_t block_log2 = std::countr_zero(block_bytes);
    size = c.is_tiled_3d_endian_scale & 2
        ? rex::xenos::GetTiledAddressUpperBound3D(width, c.size_blocks[1], c.size_blocks[2],
            c.guest_pitch_aligned, c.guest_z_stride_block_rows_aligned, block_log2)
        : rex::xenos::GetTiledAddressUpperBound2D(width, c.size_blocks[1],
            c.guest_pitch_aligned, block_log2);
  } else {
    // The pinned shader's linear pitch is in bytes, tiled pitch in blocks.
    const VkDeviceSize row = VkDeviceSize(width) * block_bytes;
    size = (VkDeviceSize(c.size_blocks[2] - 1) * c.guest_z_stride_block_rows_aligned +
        c.size_blocks[1] - 1) * c.guest_pitch_aligned + row;
  }
  // Storage elements are vectors. A partial final vector may read as zero
  // with robust buffer access even when the requested texel is in bounds.
  const VkDeviceSize element = VkDeviceSize(1) << element_log2;
  return (size + element - 1) / element * element;
}
}
struct VulkanRender::TextureResource {
  const Device& device;
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkDeviceSize bytes = 0;
  TextureResource(const Device& d, VkImageCreateInfo info, VkComponentMapping swizzle)
      : device(d) {
    const auto& fn = device.GetFunctions();
    CheckVulkan(fn.vkCreateImage(device.GetDevice(), &info, nullptr, &image), "create Native texture");
    try {
      VkMemoryRequirements requirements;
      fn.vkGetImageMemoryRequirements(device.GetDevice(), image, &requirements);
      auto types = requirements.memoryTypeBits & device.GetMemoryTypes().device_local;
      if (!types) types = requirements.memoryTypeBits;
      if (!types) throw std::runtime_error("Native Vulkan: no texture memory type");
      VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      allocate.allocationSize = bytes = requirements.size;
      allocate.memoryTypeIndex = std::countr_zero(types);
      CheckVulkan(fn.vkAllocateMemory(device.GetDevice(), &allocate, nullptr, &memory), "allocate Native texture");
      CheckVulkan(fn.vkBindImageMemory(device.GetDevice(), image, memory, 0), "bind Native texture");
      VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view_info.image = image;
      // The SPIR-V translator selects the cube face as an array layer.
      // Both live and null textures must match the shader's OpTypeImage.
      view_info.viewType = info.imageType == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                                                             : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      view_info.format = info.format;
      view_info.components = swizzle;
      view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, info.mipLevels, 0, info.arrayLayers};
      CheckVulkan(fn.vkCreateImageView(device.GetDevice(), &view_info, nullptr, &view), "create Native texture view");
    } catch (...) {
      fn.vkDestroyImage(device.GetDevice(), image, nullptr);
      if (memory) fn.vkFreeMemory(device.GetDevice(), memory, nullptr);
      throw;
    }
  }
  ~TextureResource() {
    const auto& fn = device.GetFunctions();
    fn.vkDestroyImageView(device.GetDevice(), view, nullptr);
    fn.vkDestroyImage(device.GetDevice(), image, nullptr);
    fn.vkFreeMemory(device.GetDevice(), memory, nullptr);
  }
};
void VulkanRender::TextureWatch(void*, void* data, uint64_t range, bool) {
  auto& entry = *static_cast<TextureEntry*>(data);
  std::atomic_ref(entry.outdated).store(true, std::memory_order_relaxed);
  entry.watches[range] = nullptr;
}
void VulkanRender::Unwatch(TextureEntry& entry) {
  auto lock = mirror_->Lock();
  for (auto& watch : entry.watches) {
    if (watch) mirror_->Unwatch(watch);
    watch = nullptr;
  }
}
void VulkanRender::LoadTextureGpu(const TextureLoadPlan& plan, VkImage image, uint32_t levels,
                                  uint32_t block_bytes, uint32_t block_width, VkExtent3D extent,
                                  const ScaledSource* scaled) {
  static_assert(std::tuple_size_v<decltype(load_pipelines_)> == size_t(LoadShader::kCount));
  const auto& fn = device_.GetFunctions();
  const auto vk = device_.GetDevice();
  if (!load_layout_) {
    const VkDescriptorSetLayout sets[]{storage_layout_, storage_layout_};
    const VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(LoadConstants)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 2;  // destination, source (TextureCache kLoadDescriptorSetIndex*)
    layout.pSetLayouts = sets;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &constants;
    CheckVulkan(fn.vkCreatePipelineLayout(vk, &layout, nullptr, &load_layout_), "create texture load layout");
  }
  auto& pipeline = (scaled ? load_pipelines_scaled_ : load_pipelines_)[size_t(plan.shader)];
  if (!pipeline.valid()) {
    std::span<const uint32_t> code;
    if (scaled) switch (plan.shader) {
      case LoadShader::k8bpb: code = kTextureLoad8BPBScaledCS; break;
      case LoadShader::k16bpb: code = kTextureLoad16BPBScaledCS; break;
      case LoadShader::k32bpb: code = kTextureLoad32BPBScaledCS; break;
      case LoadShader::k64bpb: code = kTextureLoad64BPBScaledCS; break;
      case LoadShader::k128bpb: code = kTextureLoad128BPBScaledCS; break;
      case LoadShader::kDepthUnorm: code = kTextureLoad32FloatScaledCS; break;
      case LoadShader::kDepthFloat: code = kTextureLoadDepthFloatScaledCS; break;
      default: throw std::logic_error("Native Vulkan: scaled texture load shader without SPIR-V");
    } else switch (plan.shader) {
      case LoadShader::k8bpb: code = kTextureLoad8BPBCS; break;
      case LoadShader::k16bpb: code = kTextureLoad16BPBCS; break;
      case LoadShader::k32bpb: code = kTextureLoad32BPBCS; break;
      case LoadShader::k64bpb: code = kTextureLoad64BPBCS; break;
      case LoadShader::k128bpb: code = kTextureLoad128BPBCS; break;
      case LoadShader::kDepthUnorm: code = kTextureLoad32FloatCS; break;
      case LoadShader::kDepthFloat: code = kTextureLoadDepthFloatCS; break;
      default: throw std::logic_error("Native Vulkan: texture load shader without SPIR-V");
    }
    pipeline = ComputePipeline(load_layout_, code);
  }
  Begin();
  auto& arena = arenas_[submissions_.current_slot()];
  const VkDeviceSize need = (plan.scratch_bytes + 65535) & ~VkDeviceSize(65535);
  UploadPage* page = nullptr;
  for (auto& candidate : arena.load_scratch)
    if (candidate.buffer->size() - candidate.used >= need) { page = &candidate; break; }
  if (!page) {
    arena.load_scratch.push_back({std::make_unique<VulkanBuffer>(device_, std::max<VkDeviceSize>(need, 64ull << 20),
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VulkanBuffer::Access::kDevice)});
    page = &arena.load_scratch.back();
  }
  const VkDeviceSize offset = page->used;
  page->used += need;
  if (uint64_t(offset) + need > UINT32_MAX) throw std::runtime_error("Native Vulkan: texture load scratch offset");
  const VkDeviceSize storage_limit = device_.GetProperties().maxStorageBufferRange;
  const VkDeviceSize alignment = std::max<VkDeviceSize>(device_.GetProperties().minStorageBufferOffsetAlignment,
      VkDeviceSize(1) << std::max(plan.source_bpe_log2, plan.dest_bpe_log2));
  auto bind = [&](VkDescriptorSet& set, VkBuffer buffer, VulkanStorageBufferRange range) {
    if (set) return;
    set = AllocateDescriptors(storage_layout_);
    const VkDescriptorBufferInfo info{buffer, range.offset, range.size};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    fn.vkUpdateDescriptorSets(vk, 1, &write, 0, nullptr);
  };
  const bool full_source = guest_buffer_->size() <= storage_limit;
  const bool full_dest = page->buffer->size() <= storage_limit;
  if (full_source) bind(arena.guest_load_set, guest_buffer_->handle(), {0, guest_buffer_->size()});
  if (full_dest) bind(page->load_set, page->buffer->handle(), {0, page->buffer->size()});
  auto window_set = [&](const VulkanBuffer& buffer, VulkanStorageBufferRange range) {
    auto& set = arena.load_range_sets[{uint64_t(buffer.handle()), range.offset, range.size}];
    bind(set, buffer.handle(), range);
    return set;
  };
  EndRendering();
  // Scaled kernels address from the view start (guest_offset 0 is the base or
  // mip page), as in the pinned VulkanTextureCache.
  VkDescriptorSet scaled_base = VK_NULL_HANDLE, scaled_mip = VK_NULL_HANDLE;
  if (scaled) {
    if (scaled->base_bytes) scaled_base = StorageSet(UseScaled(scaled->base, scaled->base_bytes,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT));
    if (scaled->mip_bytes) scaled_mip = StorageSet(UseScaled(scaled->mip, scaled->mip_bytes,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT));
  }
  // Resolve results are resident in the guest buffer; CPU-written pages were
  // uploaded by RequestRange before this load.
  if (!scaled) UseBuffer(guest_buffer_->handle(), guest_access_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
  // Earlier copies of this command buffer may still read the reused scratch.
  VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  cmd_.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 1, &barrier, 0, nullptr, 0, nullptr);
  cmd_.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  VkDescriptorSet previous_sets[2]{};
  for (const auto& dispatch : plan.dispatches) {
    auto constants = dispatch.constants;
    constants.host_offset += uint32_t(offset);
    VkDescriptorSet sets[]{page->load_set, arena.guest_load_set};
    if (scaled) sets[1] = dispatch.mips ? scaled_mip : scaled_base;
    else if (!full_source) {
      const auto range = TextureStorageBufferRange(guest_buffer_->size(), constants.guest_offset,
          LoadSourceExtent(constants, block_bytes, plan.source_bpe_log2), storage_limit, alignment);
      sets[1] = window_set(*guest_buffer_, range);
      constants.guest_offset -= uint32_t(range.offset);
    }
    if (!full_dest) {
      const auto range = TextureStorageBufferRange(page->buffer->size(), constants.host_offset,
          VkDeviceSize(constants.host_pitch) * constants.size_blocks[1] * constants.size_blocks[2],
          storage_limit, alignment);
      sets[0] = window_set(*page->buffer, range);
      constants.host_offset -= uint32_t(range.offset);
    }
    if (sets[0] != previous_sets[0] || sets[1] != previous_sets[1]) {
      cmd_.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_layout_, 0, 2, sets, 0, nullptr);
      std::copy_n(sets, 2, previous_sets);
    }
    cmd_.PushConstants(load_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);
    cmd_.Dispatch(dispatch.groups[0], dispatch.groups[1], dispatch.groups[2]);
  }
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  cmd_.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 1, &barrier, 0, nullptr, 0, nullptr);
  std::vector<VkBufferImageCopy> copies;
  for (const auto& region : PlanBufferImageRegions(plan, levels, block_bytes, block_width,
                                                   {extent.width, extent.height, extent.depth})) {
    VkBufferImageCopy copy{};
    copy.bufferOffset = offset + region.buffer_offset;
    copy.bufferRowLength = region.row_length;
    copy.bufferImageHeight = region.image_height;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, region.level, region.layer, 1};
    copy.imageExtent = {region.extent[0], region.extent[1], region.extent[2]};
    copies.push_back(copy);
  }
  cmd_.CopyBufferToImage(page->buffer->handle(), image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            uint32_t(copies.size()), copies.data());
}
void VulkanRender::DestroyTextures() {
  for (auto& [key, entry] : textures_) Unwatch(entry);
  textures_.clear();
  null_textures_.fill({});
  for (auto& [key, sampler] : samplers_) device_.GetFunctions().vkDestroySampler(device_.GetDevice(), sampler, nullptr);
  samplers_.clear();
  for (auto& [shader, layout] : texture_layouts_)
    device_.GetFunctions().vkDestroyDescriptorSetLayout(device_.GetDevice(), layout, nullptr);
  texture_layouts_.clear();
}
VkDescriptorSetLayout VulkanRender::TextureLayout(SPIRVShader* shader) {
  if (auto found = texture_layouts_.find(shader); found != texture_layouts_.end()) return found->second;
  std::vector<VkDescriptorSetLayoutBinding> bindings;
  if (shader) {
    const auto stage = shader->GetType() == ShaderType::kVertex ? VkShaderStageFlags(VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) : VkShaderStageFlags(VK_SHADER_STAGE_FRAGMENT_BIT);
    const auto images = shader->GetTextureBindingsAfterTranslation().size();
    const auto samplers = shader->GetSamplerBindingsAfterTranslation().size();
    for (uint32_t i = 0; i < images + samplers; ++i)
      bindings.push_back({i, i < images ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                          1, VkShaderStageFlags(stage), nullptr});
  }
  VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  info.bindingCount = uint32_t(bindings.size());
  info.pBindings = bindings.data();
  VkDescriptorSetLayout layout = VK_NULL_HANDLE;
  CheckVulkan(device_.GetFunctions().vkCreateDescriptorSetLayout(device_.GetDevice(), &info, nullptr, &layout),
              "create Native texture descriptor layout");
  texture_layouts_.emplace(shader, layout);
  return layout;
}
void VulkanRender::SyncTextureReads(const RegisterFile& regs, SPIRVShader* shader) {
  if (!shader || (!HasGuestWrites() && !lazy_writes_)) return;
  for (const auto& binding : shader->GetTextureBindingsAfterTranslation()) {
    const auto fetch = regs.GetTextureFetch(binding.fetch_constant);
    if (!TextureViewActive(fetch, binding.dimension, binding.is_signed, settings_.allow_invalid_fetch_constants.Get(),
            (forced_filtering_mask_ >> binding.fetch_constant) & 1u)) continue;
    // GPU loads consume the resident guest buffer directly, with UseBuffer
    // ordering the preceding resolve before the load dispatch. Publishing that
    // resolve to CPU memory here would submit and wait in the middle of an
    // otherwise GPU-only dependency. CPU conversions (including scaled resolve
    // snapshots) still need their bytes before any draw bindings are allocated.
    if (!NeedsCpuConversion(fetch.format, binding.is_signed, false)) continue;
    uint32_t w, h, d, base, mip, low, high;
    rex::xenos::GetSubresourcesFromFetchConstant(fetch, &w, &h, &d, &base, &mip, &low, &high);
    uint32_t guest_pitch = fetch.pitch;
    if (fetch.dimension == DataDimension::k1D) rex::xenos::RemapWide1DTexture(w, h, guest_pitch, high);
    const auto layout = rex::xenos::GetGuestTextureLayout(fetch.dimension, guest_pitch,
        w + 1, h + 1, d + 1, fetch.tiled, fetch.format, fetch.packed_mips, base != 0, high);
    if (base) SyncGuestRead(base << 12, (layout.base.level_data_extent_bytes + 3) & ~3u, 0xFF);
    if (mip && high) SyncGuestRead(mip << 12, (layout.mips_total_extent_bytes + 3) & ~3u, 0xFF);
  }
}
VkDescriptorSet VulkanRender::BindTextures(const RegisterFile& regs, rex::IPhysicalMemory& memory,
                                          SPIRVShader* shader, uint64_t uses_before_draw) {
  const auto layout_handle = TextureLayout(shader);
  auto& arena = arenas_[submissions_.current_slot()];
  auto& cached = arena.texture_sets[layout_handle];
  if (!shader) {
    if (!cached.set) cached.set = AllocateDescriptors(layout_handle);
    return cached.set;
  }
  const auto& fn = device_.GetFunctions();
  const auto& bindings = shader->GetTextureBindingsAfterTranslation();
  const auto& sampler_bindings = shader->GetSamplerBindingsAfterTranslation();
  std::vector<VkDescriptorImageInfo> infos(bindings.size() + sampler_bindings.size());
  auto transition = [&](VkImage image, uint32_t levels, uint32_t layers, bool ready, bool refresh = false) {
    EndRendering();
    constexpr VkPipelineStageFlags readers = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = ready ? VK_ACCESS_TRANSFER_WRITE_BIT : refresh ? VK_ACCESS_SHADER_READ_BIT : 0;
    barrier.dstAccessMask = ready ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = ready ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL :
        refresh ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
    cmd_.PipelineBarrier(ready ? VK_PIPELINE_STAGE_TRANSFER_BIT : refresh ? readers : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        ready ? readers : VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier);
  };
  for (size_t i = 0; i < bindings.size(); ++i) {
    const auto& binding = bindings[i];
    const auto fetch = regs.GetTextureFetch(binding.fetch_constant);
    uint32_t w = 0, h = 0, d = 0, base = 0, mip = 0, low = 0, high = 0;
    bool active = TextureViewActive(fetch, binding.dimension, binding.is_signed, settings_.allow_invalid_fetch_constants.Get(),
            (forced_filtering_mask_ >> binding.fetch_constant) & 1u);
    if (active) rex::xenos::GetSubresourcesFromFetchConstant(fetch, &w, &h, &d, &base, &mip, &low, &high);
    active &= base || mip || (fetch.swizzle & 0b110110110110) == 0b100100100100;
    uint32_t guest_pitch = fetch.pitch;
    if (active && fetch.dimension == DataDimension::k1D)
      rex::xenos::RemapWide1DTexture(w, h, guest_pitch, high);
    // The console's 1D encoding is linear and unpacked. Invalid 1D fetches
    // produce the same zero view used by the shared Native texture contract.
    if (fetch.dimension == DataDimension::k1D && (fetch.tiled || fetch.packed_mips))
      active = false;
    std::shared_ptr<TextureResource> resource;
    if (!active) {
      const unsigned kind = binding.dimension == FetchOpDimension::kCube ? 2 :
                            binding.dimension == FetchOpDimension::k3DOrStacked ? 1 : 0;
      auto& null = null_textures_[kind];
      if (!null) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = kind == 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {1, 1, 1};
        image.mipLevels = 1;
        image.arrayLayers = kind == 2 ? 6 : 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        null = std::make_shared<TextureResource>(device_, image, VkComponentMapping{});
        transition(null->image, 1, image.arrayLayers, false);
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, image.arrayLayers};
        cmd_.ClearColorImage(null->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        transition(null->image, 1, image.arrayLayers, true);
      }
      resource = null;
    } else {
      if (fetch.border_size || (fetch.dimension == DataDimension::k3D && fetch.stacked))
        throw std::runtime_error("Native Vulkan: unsupported texture border/stacked volume storage");
      const bool volume = fetch.dimension == DataDimension::k3D && binding.dimension == FetchOpDimension::k3DOrStacked;
      if (fetch.dimension == DataDimension::k3D && !volume) high = base ? 0 : low;
      const bool cube = fetch.dimension == DataDimension::kCube;
      const unsigned layers = cube || (fetch.dimension == DataDimension::k2DOrStacked && fetch.stacked) ? d + 1 : 1;
      const unsigned levels = high + 1;
      const auto format = TextureFormatFor(fetch, binding.is_signed);
      TextureLoadInput input{fetch.format, fetch.dimension, fetch.endianness, bool(fetch.tiled), bool(fetch.packed_mips),
          w + 1, h + 1, d + 1, guest_pitch, base << 12, mip << 12, high, volume, layers,
          format.conversion, bool(binding.is_signed), false};
      // As on D3D12, only scaled lookups need page extents before the
      // cache check. Every miss or invalidation still validates its input.
      uint32_t base_bytes = 0, mip_bytes = 0;
      auto measure = [&] {
        const auto layout = input.Layout();
        base_bytes = base ? (layout.base.level_data_extent_bytes + 3) & ~3u : 0;
        mip_bytes = mip && high ? (layout.mips_total_extent_bytes + 3) & ~3u : 0;
        if (uint64_t(input.base) + base_bytes > GuestMemoryMirror::kSize ||
            uint64_t(input.mip) + mip_bytes > GuestMemoryMirror::kSize)
          throw std::runtime_error("Native Vulkan: texture outside physical memory");
      };
      if (scaled_.enabled()) measure();
      const auto* scale_format = FormatInfo::Get(input.format);
      // Resolved data at resolution scale is GPU resident: texels the pinned
      // texture_load_*_scaled kernels read. Formats Native converts on the CPU
      // are loaded from the canonical 1x bytes instead.
      const bool scaled_data = scaled_.enabled() &&
          (scaled_.Overlaps(input.base, base_bytes) || scaled_.Overlaps(input.mip, mip_bytes));
      const char* unscaled = !scaled_data ? nullptr : input.host_volume ? "volume view" :
          scale_format->block_width != 1 || scale_format->block_height != 1 ? "compressed format" :
          format.bytes != scale_format->GetBytesPerBlock() || format.block != 1 ||
          GpuLoadShader(input) == LoadShader::kUnknown ? "CPU-converted format" : nullptr;
      const bool scaled_texture = scaled_data && !unscaled;
      if (scaled_texture) { input.scale_x=scale_x_; input.scale_y=scale_y_;
        textures_resolution_scaled_ |= uint32_t(1) << binding.fetch_constant; }
      const TextureKey key{input.scale_x, input.scale_y, base, mip, w, h, d, levels, fetch.pitch, uint32_t(fetch.format), fetch.swizzle,
          uint32_t(fetch.tiled) | uint32_t(fetch.packed_mips) << 1 | uint32_t(fetch.endianness) << 2 |
          uint32_t(fetch.dimension) << 4 | uint32_t(fetch.stacked) << 6 | uint32_t(binding.is_signed) << 7 |
          uint32_t(volume) << 8 | uint32_t(fetch.num_format) << 9};
      auto found = textures_.find(key);
      bool current = false;
      if (found != textures_.end()) {
        current = !std::atomic_ref(found->second.outdated).load(std::memory_order_relaxed);
      }
      if (current) {
        resource = found->second.resource;
        found->second.last_use = ++texture_use_;
      } else {
        if (!scaled_.enabled()) measure();
        // Same key means the same immutable image and view description. A
        // barrier orders prior draws on this queue, but cannot protect a
        // binding already selected for the draw we haven't recorded yet.
        const bool refresh = found != textures_.end() && found->second.last_use <= uses_before_draw;
        if (found != textures_.end()) {
          Unwatch(found->second);
          if (refresh) resource = found->second.resource;
          else submissions_.Retain(found->second.resource);
          texture_bytes_ -= found->second.resource->bytes;
          textures_.erase(found);
        }
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        image.format = format.vk;
        image.extent = {(w + 1)*input.scale_x, (h + 1)*input.scale_y, volume ? d + 1 : 1};
        if (image.extent.width>device_.GetProperties().maxImageDimension2D || image.extent.height>device_.GetProperties().maxImageDimension2D)
          throw std::runtime_error("Native: scaled texture exceeds Vulkan image dimensions");
        image.mipLevels = levels;
        image.arrayLayers = layers;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        auto component = [&](unsigned channel) {
          const uint32_t value = uint32_t(fetch.swizzle >> (channel * 3)) & 7u;
          if (value > 5) throw std::runtime_error("Native Vulkan: reserved texture swizzle");
          return value == 4 ? VK_COMPONENT_SWIZZLE_ZERO : value == 5 ? VK_COMPONENT_SWIZZLE_ONE :
              VkComponentSwizzle(uint32_t(VK_COMPONENT_SWIZZLE_R) + std::min(value, format.components - 1));
        };
        if (!refresh) {
          resource = std::make_shared<TextureResource>(device_, image,
              VkComponentMapping{component(0), component(1), component(2), component(3)});
        }
        constexpr uint64_t kBudget = 1ull << 30;
        while (!textures_.empty() && (textures_.size() >= 4096 || texture_bytes_ + resource->bytes > kBudget)) {
          auto oldest = std::min_element(textures_.begin(), textures_.end(),
              [](const auto& a, const auto& b) { return a.second.last_use < b.second.last_use; });
          Unwatch(oldest->second);
          submissions_.Retain(oldest->second.resource);
          texture_bytes_ -= oldest->second.resource->bytes;
          textures_.erase(oldest);
        }
        auto& entry = textures_.emplace(key, TextureEntry{resource, false, ++texture_use_}).first->second;
        texture_bytes_ += resource->bytes;
        {
          auto lock = mirror_->Lock();
          if (base_bytes) entry.watches[0] = mirror_->Watch(input.base, base_bytes, TextureWatch, this, &entry, 0);
          if (mip_bytes) entry.watches[1] = mirror_->Watch(input.mip, mip_bytes, TextureWatch, this, &entry, 1);
        }
        // RequestRange arms physical write faults as well as making the mirror
        // current, so subsequent CPU writes invalidate the resident texture.
        if (base_bytes) mirror_->RequestRange(input.base, base_bytes);
        if (mip_bytes) mirror_->RequestRange(input.mip, mip_bytes);
        // The shared load shaders write the guest block layout, which equals the
        // CPU conversion output whenever GpuLoadShader selects one.
        const auto* guest_format = FormatInfo::Get(input.format);
        const auto shader_index = format.bytes != guest_format->GetBytesPerBlock() ||
            format.block != guest_format->block_width ? LoadShader::kUnknown : GpuLoadShader(input);
        if (!base_bytes && !mip_bytes) {
          // Only ZERO/ONE view components are sampled; no guest bytes are read.
          transition(resource->image, levels, layers, false, refresh);
          transition(resource->image, levels, layers, true);
        } else if (scaled_texture) {
          const unsigned pixel_log2 = std::countr_zero(guest_format->GetBytesPerBlock());
          if (base_bytes) ReplicateScaled(input.base, base_bytes, pixel_log2, true);
          if (mip_bytes) ReplicateScaled(input.mip, mip_bytes, pixel_log2, true);
          const ScaledSource source{input.base, base_bytes, input.mip, mip_bytes};
          transition(resource->image, levels, layers, false, refresh);
          LoadTextureGpu(PlanGpuTextureLoad(input, shader_index), resource->image, levels, format.bytes,
                         format.block, image.extent, &source);
          transition(resource->image, levels, layers, true);
        } else if (shader_index != LoadShader::kUnknown) {
          transition(resource->image, levels, layers, false, refresh);
          LoadTextureGpu(PlanGpuTextureLoad(input, shader_index), resource->image, levels, format.bytes,
                         format.block, image.extent);
          transition(resource->image, levels, layers, true);
        } else {
          // These reads were synchronized before any descriptor sets of the draw
          // were allocated, so a resolve cannot strand half-recorded draw state.
          if (GuestWritesOverlap(input.base, base_bytes) || GuestWritesOverlap(input.mip, mip_bytes))
            throw std::logic_error("Native Vulkan: CPU texture conversion overlaps pending resolve");
          std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(layers * levels);
          std::vector<VkBufferImageCopy> copies;
          uint64_t bytes = 0;
          for (unsigned layer = 0; layer < layers; ++layer) for (unsigned level = 0; level < levels; ++level) {
            auto& footprint = footprints[layer * levels + level];
            const unsigned width = std::max(1u, ((w + 1)*input.scale_x) >> level), height = std::max(1u, ((h + 1)*input.scale_y) >> level);
            const unsigned depth = volume ? std::max(1u, (d + 1) >> level) : 1;
            const unsigned row = (((width + format.block - 1) / format.block * format.bytes + 255) / 256) * 256;
            bytes = (bytes + 511) & ~uint64_t(511);
            footprint.Offset = bytes;
            footprint.Footprint = {format.conversion, width, height, depth, row};
            VkBufferImageCopy copy{};
            copy.bufferOffset = bytes;
            copy.bufferRowLength = row / format.bytes * format.block;
            copy.bufferImageHeight = ((height + format.block - 1) / format.block) * format.block;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
            copy.imageExtent = {width, height, depth};
            if (base || level) copies.push_back(copy);
            bytes += uint64_t(row) * ((height + format.block - 1) / format.block) * depth;
          }
          std::vector<uint8_t> linear(size_t(bytes), 0);
          const std::span<const uint8_t> base_source(base_bytes ? reinterpret_cast<const uint8_t*>(memory.GetReadOnlyPhysicalSpan({input.base, base_bytes}).value().data()) : nullptr, base_bytes);
          const std::span<const uint8_t> mip_source(mip_bytes ? reinterpret_cast<const uint8_t*>(memory.GetReadOnlyPhysicalSpan({input.mip, mip_bytes}).value().data()) : nullptr, mip_bytes);
          ConvertTextureCpu(input, base_source, mip_source, footprints, linear.data());
          const auto upload = Upload(linear.data(), bytes, 512);
          for (auto& copy : copies) copy.bufferOffset += upload.offset;
          transition(resource->image, levels, layers, false, refresh);
          cmd_.CopyBufferToImage(upload.buffer, resource->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    uint32_t(copies.size()), copies.data());
          transition(resource->image, levels, layers, true);
        }
      }
    }
    infos[i].imageView = resource->view;
    infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    submissions_.Retain(resource);
  }
  for (size_t i = 0; i < sampler_bindings.size(); ++i) {
    const auto& binding = sampler_bindings[i];
    const auto fetch = regs.GetTextureFetch(binding.fetch_constant);
    const auto mag = binding.mag_filter == TextureFilter::kUseFetchConst ? fetch.mag_filter : binding.mag_filter;
    const auto min = binding.min_filter == TextureFilter::kUseFetchConst ? fetch.min_filter : binding.min_filter;
    const auto mip = binding.mip_filter == TextureFilter::kUseFetchConst ? fetch.mip_filter : binding.mip_filter;
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = mag == TextureFilter::kLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.minFilter = min == TextureFilter::kLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = mip == TextureFilter::kLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ClampMode cx, cy, cz;
    rex::xenos::GetClampModesForDimension(fetch, cx, cy, cz);
    info.addressModeU = AddressMode(cx, device_.GetProperties().samplerMirrorClampToEdge);
    info.addressModeV = AddressMode(cy, device_.GetProperties().samplerMirrorClampToEdge);
    info.addressModeW = AddressMode(cz, device_.GetProperties().samplerMirrorClampToEdge);
    const auto aniso = quality_.Anisotropy(std::min(binding.aniso_filter == AnisoFilter::kUseFetchConst ? fetch.aniso_filter : binding.aniso_filter,
                               AnisoFilter::kMax161));
    info.maxAnisotropy = 1;
    if (aniso != AnisoFilter::kDisabled) {
      if (!device_.GetProperties().samplerAnisotropy) throw std::runtime_error("Native Vulkan: anisotropy unavailable");
      info.anisotropyEnable = VK_TRUE;
      info.maxAnisotropy = std::min(float(1u << (uint32_t(aniso) - 1)), device_.GetProperties().maxSamplerAnisotropy);
      info.magFilter = info.minFilter = VK_FILTER_LINEAR;
      info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    }
    uint32_t low, high;
    rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr, &low, &high);
    info.minLod = float(low);
    info.maxLod = mip == TextureFilter::kBaseMap ? info.minLod + 0.25f : float(high);
    const bool border = info.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
        info.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || info.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    info.borderColor = border && fetch.border_color == BorderColor::k_ABGR_White
        ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : border && fetch.force_bc_w_to_max
        ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (border && (fetch.border_color == BorderColor::k_ACBYCR_Black || fetch.border_color == BorderColor::k_ACBCRY_Black))
      throw std::runtime_error("Native Vulkan: YCbCr sampler border color is not implemented");
    // Key every variable creation field, without struct padding or pointers.
    const SamplerKey key{uint32_t(info.magFilter), uint32_t(info.minFilter), uint32_t(info.mipmapMode),
        uint32_t(info.addressModeU), uint32_t(info.addressModeV), uint32_t(info.addressModeW),
        info.anisotropyEnable, std::bit_cast<uint32_t>(info.maxAnisotropy), std::bit_cast<uint32_t>(info.minLod),
        std::bit_cast<uint32_t>(info.maxLod), uint32_t(info.borderColor)};
    auto [it, created] = samplers_.try_emplace(key, VK_NULL_HANDLE);
    if (created) CheckVulkan(fn.vkCreateSampler(device_.GetDevice(), &info, nullptr, &it->second), "create Native texture sampler");
    infos[bindings.size() + i].sampler = it->second;
  }
  // Resolve invalidations and retain the actual views before comparing.
  // The pool, views and samplers outlive the submission. Never overwrite
  // a set referenced by an earlier draw, even when using deferred commands.
  if (cached.set && std::equal(infos.begin(), infos.end(), cached.bindings.begin(), cached.bindings.end(),
          [](const auto& a, const auto& b) {
            return a.imageView == b.imageView && a.sampler == b.sampler && a.imageLayout == b.imageLayout;
          })) return cached.set;
  const auto set = AllocateDescriptors(layout_handle);
  arena.image_descriptors += uint32_t(bindings.size());
  arena.sampler_descriptors += uint32_t(sampler_bindings.size());
  std::vector<VkWriteDescriptorSet> writes(infos.size());
  for (size_t i = 0; i < writes.size(); ++i) {
    auto& write = writes[i];
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.dstBinding = uint32_t(i);
    write.descriptorCount = 1;
    write.descriptorType = i < bindings.size() ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
    write.pImageInfo = &infos[i];
  }
  fn.vkUpdateDescriptorSets(device_.GetDevice(), uint32_t(writes.size()), writes.data(), 0, nullptr);
  cached = {set, std::move(infos)};
  return set;
}
}
