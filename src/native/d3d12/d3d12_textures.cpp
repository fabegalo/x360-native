#include "d3d12_render.h"
#include "../quality/settings.h"
#include "../textures/texture.h"
#include "../textures/texture_block.h"
#include "../textures/texture_load.h"
#include <rex/xenos/texture.h>
#include <rex/logging/log_category.h>
#include <xxhash.h>
#include <cstring>
#include <stdexcept>
#include <cfloat>
#include <bit>
namespace x360n::native {
using namespace rex::gpu;
using rex::xenos::RegisterFile;
namespace xenos = rex::xenos;
using namespace rex::xenos;
namespace {
void Require(bool v, const char* t) { if (!v) throw std::runtime_error(std::string("Native texture: ") + t); }
DXGI_FORMAT Format(TextureFormat f, bool sign) {
  switch(GetBaseFormat(f)) {
    case TextureFormat::k_2_10_10_10:
      return sign ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
    case TextureFormat::k_4_4_4_4:
      return sign ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    case TextureFormat::k_8: return sign ? DXGI_FORMAT_R8_SNORM : DXGI_FORMAT_R8_UNORM;
    case TextureFormat::k_8_8: return sign ? DXGI_FORMAT_R8G8_SNORM : DXGI_FORMAT_R8G8_UNORM;
    case TextureFormat::k_8_8_8_8: return sign ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    case TextureFormat::k_16: return sign ? DXGI_FORMAT_R16_SNORM : DXGI_FORMAT_R16_UNORM;
    case TextureFormat::k_16_16: return sign ? DXGI_FORMAT_R16G16_SNORM : DXGI_FORMAT_R16G16_UNORM;
    case TextureFormat::k_16_16_16_16: return sign ? DXGI_FORMAT_R16G16B16A16_SNORM : DXGI_FORMAT_R16G16B16A16_UNORM;
    case TextureFormat::k_16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
    case TextureFormat::k_24_8: case TextureFormat::k_24_8_FLOAT:
    case TextureFormat::k_32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case TextureFormat::k_32_32_FLOAT: return DXGI_FORMAT_R32G32_FLOAT;
    case TextureFormat::k_32_32_32_32_FLOAT: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case TextureFormat::k_DXT1: case TextureFormat::k_DXT2_3: case TextureFormat::k_DXT4_5:
    case TextureFormat::k_DXT5A: case TextureFormat::k_DXN:
      // Only reached when a signed component is actually sampled.
      if (sign) throw std::runtime_error("Native signed block-compressed texture format " + std::to_string(uint32_t(f)) + " not implemented");
      return GetBaseFormat(f) == TextureFormat::k_DXT1 ? DXGI_FORMAT_BC1_UNORM :
          GetBaseFormat(f) == TextureFormat::k_DXT2_3 ? DXGI_FORMAT_BC2_UNORM :
          GetBaseFormat(f) == TextureFormat::k_DXT4_5 ? DXGI_FORMAT_BC3_UNORM :
          GetBaseFormat(f) == TextureFormat::k_DXT5A ? DXGI_FORMAT_BC4_UNORM : DXGI_FORMAT_BC5_UNORM;
    case TextureFormat::k_16_16_FLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case TextureFormat::k_16_16_16_16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: throw std::runtime_error("Native texture format " + std::to_string(uint32_t(f)) + " not implemented");
  }
}
// Pinned D3D12 mapping: halfway and mirror-to-border modes have no host
// equivalent and are normalized exactly as NormalizeClampMode does.
D3D12_TEXTURE_ADDRESS_MODE Clamp(ClampMode c) {
  switch(c) { case ClampMode::kRepeat: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case ClampMode::kMirroredRepeat: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case ClampMode::kClampToEdge: case ClampMode::kClampToHalfway: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case ClampMode::kMirrorClampToEdge: case ClampMode::kMirrorClampToHalfway:
    case ClampMode::kMirrorClampToBorder: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    case ClampMode::kClampToBorder: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    default: throw std::runtime_error("Native texture clamp mode not implemented"); }
}
}
size_t D3D12Render::BindingMemoSlot(const FetchKey& key) {
  auto pair = [&](unsigned i) { return uint64_t(key[i]) | uint64_t(key[i + 1]) << 32; };
  const uint64_t mixed = (pair(0) * 0x9E3779B97F4A7C15u) ^ (pair(2) * 0xC2B2AE3D27D4EB4Fu) ^
      ((pair(4) + key[6] * 0x100000001B3u) * 0x165667B19E3779F9u);
  return size_t((mixed ^ mixed >> 29) * 0x9E3779B97F4A7C15u >> 55);
}
D3D12Render::TextureTables D3D12Render::BindTextures(const RegisterFile& r, rex::IPhysicalMemory& memory, DXBCShader& shader) {
  Timer timer(stats_enabled_, texture_ns_);
  TextureTables tables;
  const auto& textures = shader.GetTextureBindingsAfterTranslation();
  const auto& samplers = shader.GetSamplerBindingsAfterTranslation();
  size_t index_count = 4;
  // Translator indices are not zero-based dense binding ordinals. Include the
  // greatest assigned index, including sampler and signed-view aliases.
  for (const auto& b : textures) index_count = std::max(index_count, size_t(b.bindless_descriptor_index) + 1);
  for (const auto& b : samplers) index_count = std::max(index_count, size_t(b.bindless_descriptor_index) + 1);
  auto& indices = texture_indices_;
  indices.assign(index_count, 0);
  static_assert(sizeof(rex::xenos::TextureFetch) == 6 * sizeof(uint32_t) && kBindingMemos == 512);
  auto fetch_key = [](const rex::xenos::TextureFetch& f, uint32_t binding) {
    FetchKey key;
    std::memcpy(key.data(), &f, sizeof(f));
    key[6] = binding;
    return key;
  };
  if (!textures.empty()) {
    for (unsigned i = 0; i < textures.size(); ++i) {
      const auto& binding = textures[i]; auto f = r.GetTextureFetch(binding.fetch_constant);
      TextureBindingMemo* memo = nullptr;
      if (texture_cache_enabled_ && !scaled_.enabled()) {
        const auto key = fetch_key(f, uint32_t(binding.dimension) | uint32_t(binding.is_signed) << 8 |
            ((forced_filtering_mask_ >> binding.fetch_constant) & 1u) << 9 |
            uint32_t(settings_.allow_invalid_fetch_constants.Get()) << 10);
        memo = &texture_memos_[BindingMemoSlot(key)];
        if (memo->set && memo->key == key && (!memo->entry || (memo->evictions == texture_evictions_ &&
              !std::atomic_ref(memo->entry->outdated).load(std::memory_order_relaxed)))) {
          if (memo->entry) {
            memo->entry->last_use = ++texture_use_;
            if (stats_enabled_) ++texture_cache_hits_;
          }
          if (memo->arena != arena_serial_) {
            memo->index = TextureView(memo->entry ? memo->entry->resource.Get() : nullptr, memo->view);
            memo->arena = arena_serial_;
          } else if (stats_enabled_) ++texture_view_reuses_;
          indices.at(binding.bindless_descriptor_index) = memo->index;
          continue;
        }
        memo->set = false;
        memo->key = key;
      }
      auto remember = [&](CachedTexture* entry, const D3D12_SHADER_RESOURCE_VIEW_DESC& view, uint32_t index) {
        if (!memo) return;
        memo->index = index; memo->arena = arena_serial_; memo->evictions = texture_evictions_;
        memo->entry = entry; memo->view = view; memo->set = true;
      };
      // Use the same type and backing rules as the Xenos texture cache.
      // Invalid views read zeros and the draw still runs.
      bool valid = TextureFetchSampled(f, settings_.allow_invalid_fetch_constants.Get());
      if (!valid && invalid_texture_fetches_++ < 8)
        REXLOG_WARN("Native: texture fetch {} has type {} ({:08X} {:08X} {:08X} {:08X} {:08X} {:08X}); view is null as in the pinned texture cache",
            binding.fetch_constant, uint32_t(f.type), f.dword_0, f.dword_1, f.dword_2, f.dword_3, f.dword_4, f.dword_5);
      uint32_t wm = 0, hm = 0, dm = 0, base = 0, mip = 0, min_level = 0, max_level = 0;
      uint32_t guest_pitch = f.pitch;
      if (valid) {
        rex::xenos::GetSubresourcesFromFetchConstant(f, &wm, &hm, &dm, &base, &mip, &min_level, &max_level);
        valid = base || mip || (f.swizzle & 0b110110110110) == 0b100100100100;
        if (valid && f.dimension == DataDimension::k1D && (f.tiled || f.packed_mips)) {
          REXLOG_ERROR("Native: invalid 1D texture fetch {} (width {}, tiled {}, packed mips {}); view is null as in the pinned texture cache",
              binding.fetch_constant, wm + 1, uint32_t(f.tiled), uint32_t(f.packed_mips));
          valid = false;
        }
      }
      if (valid && f.dimension == DataDimension::k1D)
        rex::xenos::RemapWide1DTexture(wm, hm, guest_pitch, max_level);
      if (valid && f.dimension == DataDimension::k3D && f.stacked) throw std::runtime_error("Native texture dimension=" + std::to_string(uint32_t(f.dimension)) + " stacked=" + std::to_string(f.stacked) + " type=" + std::to_string(uint32_t(f.type)) + " format=" + std::to_string(uint32_t(f.format)) + " binding=" + std::to_string(binding.fetch_constant));
      Require(!valid || !f.border_size, "border texture storage not implemented");
      // Pinned D3D12 compatibility: 2D views accept 1D/2D/3D storage (3D as
      // its first slice), 3D-or-stacked views only 3D, cube views only cubes.
      // The translated shader selects the view by the fetch dimension at run
      // time, and per component between signed and unsigned results.
      if (!valid || !TextureViewActive(f, binding.dimension, binding.is_signed, settings_.allow_invalid_fetch_constants.Get(),
            (forced_filtering_mask_ >> binding.fetch_constant) & 1u)) {
        D3D12_SHADER_RESOURCE_VIEW_DESC unused{}; unused.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        unused.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (binding.dimension == FetchOpDimension::k3DOrStacked) {
          unused.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; unused.Texture3D.MipLevels = 1;
        } else {
          unused.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; unused.Texture2DArray.MipLevels = 1;
          unused.Texture2DArray.ArraySize = binding.dimension == FetchOpDimension::kCube ? 6 : 1;
        }
        const auto index = TextureView(nullptr, unused);
        indices.at(binding.bindless_descriptor_index) = index;
        remember(nullptr, unused, index);
        continue;
      }
      const bool volume = f.dimension == DataDimension::k3D;
      const bool host_volume = volume && binding.dimension == FetchOpDimension::k3DOrStacked;
      // The translator also declares a 2D alternative for stacked fetches.
      // A 2D fetch of volume storage views its first base-level slice.
      if (volume && !host_volume) max_level = base ? 0 : min_level;
      // Host texels stay normalized; the shared shader restores guest integer units.
      auto format = (ExpandedTextureBlock(f.format) || ExpandedTextureComponents(f.format, false)) ? DXGI_FORMAT_R32G32B32A32_FLOAT : Format(f.format, binding.is_signed);
      const bool depth_texture = f.format == TextureFormat::k_24_8 || f.format == TextureFormat::k_24_8_FLOAT;
      // Cube faces and stacked 2D slices are array slices of every level.
      const bool cube = f.dimension == DataDimension::kCube;
      const unsigned array_size = cube || (f.dimension == DataDimension::k2DOrStacked && f.stacked) ? dm + 1 : 1;
      const unsigned levels = max_level + 1;
      TextureLoadInput input{f.format, f.dimension, f.endianness, bool(f.tiled), bool(f.packed_mips), wm + 1, hm + 1, dm + 1,
          guest_pitch, base << 12, mip << 12, max_level, host_volume, array_size, format, bool(binding.is_signed), false};
      // The content key covers all Layout inputs. At 1x a current entry
      // already has validated extents and live page watches. At higher
      // scales we still need the extents to select the right resource.
      uint32_t base_bytes = 0, mip_bytes = 0;
      auto measure = [&] {
        const auto layout = input.Layout();
        base_bytes = (layout.base.level_data_extent_bytes + 3u) & ~3u;
        mip_bytes = max_level ? (layout.mips_total_extent_bytes + 3u) & ~3u : 0;
        Require(uint64_t(input.base) + base_bytes <= 0x20000000 &&
            uint64_t(input.mip) + mip_bytes <= 0x20000000, "texture source extent overflow");
      };
      if (scaled_.enabled()) measure();
      // The guest swizzle is applied by this per-bind view, not stored bytes.
      D3D12_SHADER_RESOURCE_VIEW_DESC view{}; view.Format = format;
      if (host_volume) {
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; view.Texture3D.MipLevels = levels;
      } else {
        // DXBC selects cube faces explicitly from a Texture2DArray.
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; view.Texture2DArray.MipLevels = levels; view.Texture2DArray.ArraySize = array_size;
      }
      unsigned components = 4;
      switch (GetBaseFormat(f.format)) {
        case TextureFormat::k_DXT5A: case TextureFormat::k_24_8: case TextureFormat::k_24_8_FLOAT: case TextureFormat::k_8: case TextureFormat::k_16: case TextureFormat::k_16_FLOAT: case TextureFormat::k_32_FLOAT: components = 1; break;
        case TextureFormat::k_DXN: case TextureFormat::k_8_8: case TextureFormat::k_16_16: case TextureFormat::k_16_16_FLOAT: case TextureFormat::k_32_32_FLOAT: components = 2; break;
        default: break;
      }
      auto component = [&](unsigned channel) { unsigned s = (f.swizzle >> (channel * 3)) & 7; Require(s <= 5, "reserved swizzle component"); return s < 4 ? std::min(s, components - 1) : s; };
      view.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(component(0), component(1), component(2), component(3));
      const auto* scale_format = FormatInfo::Get(input.format);
      // Resolved data at resolution scale is GPU resident: texels the pinned
      // texture_load_*_scaled kernels read. Formats Native converts on the CPU
      // are loaded from the canonical 1x bytes instead.
      const bool scaled_data = scaled_.enabled() &&
          (scaled_.Overlaps(input.base, base_bytes) || scaled_.Overlaps(input.mip, mip_bytes));
      const char* unscaled = !scaled_data ? nullptr : input.host_volume ? "volume view" : texture_cpu_ ? "CPU textures" :
          scale_format->block_width != 1 || scale_format->block_height != 1 ? "compressed format" :
          GpuLoadShader(input) == LoadShader::kUnknown ? "CPU-converted format" : nullptr;
      const bool scaled_texture = scaled_data && !unscaled;
      if (scaled_texture) { input.scale_x=scale_x_; input.scale_y=scale_y_;
        textures_resolution_scaled_ |= uint32_t(1) << binding.fetch_constant; }
      // Content identity: every field that selects or converts guest bytes.
      // Sampler-only fetch fields (filters, clamps, LOD, swizzle) share it.
      const TextureKey cache_key{input.scale_x, input.scale_y, base, mip, wm, hm, dm, levels, f.pitch, uint32_t(f.format),
          uint32_t(f.tiled) | uint32_t(f.packed_mips) << 1 | uint32_t(f.endianness) << 2 | uint32_t(f.dimension) << 4 |
          uint32_t(f.stacked) << 6 | uint32_t(binding.is_signed) << 7 | uint32_t(host_volume) << 8 | uint32_t(f.num_format) << 9};
      CachedTexture* entry = nullptr;
      if (texture_cache_enabled_) {
        auto found = textures_.find(cache_key);
        if (found != textures_.end()) {
          entry = &found->second;
          entry->last_use = ++texture_use_;
          const bool current = !std::atomic_ref(entry->outdated).load(std::memory_order_relaxed);
          // Unchanged since loaded: no CPU or GPU write touched its pages.
          if (current) {
            const auto index = TextureView(entry->resource.Get(), view);
            indices.at(binding.bindless_descriptor_index) = index;
            remember(entry, view, index);
            if (stats_enabled_) ++texture_cache_hits_;
            continue;
          }
        }
      }
      if (!scaled_.enabled()) measure();
      D3D12_RESOURCE_DESC d{}; d.Dimension = host_volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = uint64_t(wm + 1)*input.scale_x; d.Height = (hm + 1)*input.scale_y;
      d.DepthOrArraySize = UINT16(host_volume ? dm + 1 : array_size); d.MipLevels = UINT16(levels); d.Format = format; d.SampleDesc.Count = 1;
      Require(d.Width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && d.Height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION, "scaled texture exceeds device dimensions");
      Ptr<ID3D12Resource> texture;
      auto state = D3D12_RESOURCE_STATE_COPY_DEST;
      if (entry) {
        // Same identity, new guest bytes: rewrite in place. Barriers order the
        // copy after earlier draws of this list and before later ones.
        texture = entry->resource;
        state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Transition(texture.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
      } else {
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        Require(SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture))), "create resource");
        if (texture_cache_enabled_) {
          uint64_t cost;
          device_->GetCopyableFootprints(&d, 0, levels * array_size, 0, nullptr, nullptr, nullptr, &cost);
          if (cost <= kTextureCacheBudget) {
            // Least recently bound first; in-flight users hold their reference.
            while (!textures_.empty() && (textures_.size() >= kTextureCacheEntries || texture_cache_bytes_ + cost > kTextureCacheBudget)) {
              auto oldest = std::min_element(textures_.begin(), textures_.end(),
                  [](const auto& a, const auto& b) { return a.second.last_use < b.second.last_use; });
              texture_cache_bytes_ -= oldest->second.bytes;
              Unwatch(oldest->second);
              textures_.erase(oldest);
              ++texture_evictions_;
            }
            entry = &textures_.emplace(cache_key, CachedTexture{texture, cost, ++texture_use_}).first->second;
            texture_cache_bytes_ += cost;
          }
        }
      }
      if (entry) {
        // Watch before the mirror upload: a CPU write after this point marks
        // the texture outdated again, so no write between upload and use is lost.
        auto lock = mirror_->Lock();
        std::atomic_ref(entry->outdated).store(false, std::memory_order_relaxed);
        if (base_bytes && !entry->watches[0]) entry->watches[0] = mirror_->Watch(base << 12, base_bytes, TextureWatch, this, entry, 0);
        if (mip_bytes && !entry->watches[1]) entry->watches[1] = mirror_->Watch(mip << 12, mip_bytes, TextureWatch, this, entry, 1);
      }
      // Pages the CPU wrote are uploaded; resolve results are already resident.
      mirror_->RequestRange(base << 12, base_bytes);
      if (mip_bytes) mirror_->RequestRange(mip << 12, mip_bytes);
      const auto shader_index = texture_cpu_ ? LoadShader::kUnknown : GpuLoadShader(input);
      if (!base_bytes && !mip_bytes) {
        // A constant-only swizzle needs a valid view, with no guest data upload.
      } else if (scaled_texture) {
        const unsigned pixel_log2 = std::countr_zero(scale_format->GetBytesPerBlock());
        if (base_bytes) ReplicateScaled(base << 12, base_bytes, pixel_log2, true);
        if (mip_bytes) ReplicateScaled(mip << 12, mip_bytes, pixel_log2, true);
        const ScaledSource source{base << 12, base_bytes, mip << 12, mip_bytes};
        LoadTextureGpu(PlanGpuTextureLoad(input, shader_index), texture.Get(), &source);
        if (stats_enabled_) { ++gpu_texture_loads_; ++texture_uploads_; }
      } else if (shader_index != LoadShader::kUnknown) {
        LoadTextureGpu(PlanGpuTextureLoad(input, shader_index), texture.Get());
        if (stats_enabled_) { ++gpu_texture_loads_; ++texture_uploads_; }
      } else {
        // Draw synchronized every CPU-converted range with incomplete resolves first.
        Require(!GuestWritesOverlap(base << 12, base_bytes) && (!mip_bytes || !GuestWritesOverlap(mip << 12, mip_bytes)),
            "texture read overlaps an incomplete resolve");
        std::span<const uint8_t> base_source(reinterpret_cast<const uint8_t*>(memory.GetReadOnlyPhysicalSpan({base << 12, base_bytes}).value().data()), base_bytes);
        std::span<const uint8_t> mip_source;
        if (mip_bytes) mip_source = {reinterpret_cast<const uint8_t*>(memory.GetReadOnlyPhysicalSpan({mip << 12, mip_bytes}).value().data()), mip_bytes};
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(levels * array_size);
        uint64_t bytes;
        device_->GetCopyableFootprints(&d, 0, levels * array_size, 0, footprints.data(), nullptr, nullptr, &bytes);
        // Convert straight into the fenced upload page; every texel of every
        // footprint row is written, padding is never sampled.
        uint8_t* linear;
        auto upload = Reserve(size_t(bytes), linear);
        ConvertTextureCpu(input, base_source, mip_source, footprints, linear);
        for (unsigned subresource = 0; subresource < levels * array_size; ++subresource) {
          if (!base && subresource % levels == 0) continue;
          D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = upload.resource.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = footprints[subresource];
          src.PlacedFootprint.Offset += upload.offset;
          D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = texture.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = subresource;
          cmd_.CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        if (stats_enabled_) { ++cpu_texture_loads_; ++texture_uploads_; texture_upload_bytes_ += bytes; }
      }
      Transition(texture.Get(), state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      indices.at(binding.bindless_descriptor_index) = TextureView(texture.Get(), view);
    }
  }
  if (!samplers.empty()) {
    for (unsigned i = 0; i < samplers.size(); ++i) {
      const auto& b = samplers[i]; auto f = r.GetTextureFetch(b.fetch_constant);
      const auto key = fetch_key(f, uint32_t(b.mag_filter) | uint32_t(b.min_filter) << 8 |
          uint32_t(b.mip_filter) << 16 | uint32_t(b.aniso_filter) << 24);
      auto& memo = sampler_memos_[BindingMemoSlot(key)];
      if (memo.set && memo.key == key) {
        if (memo.arena != arena_serial_) {
          memo.index = Sampler(memo.sampler);
          memo.arena = arena_serial_;
        } else if (stats_enabled_) ++sampler_reuses_;
        indices.at(b.bindless_descriptor_index) = memo.index;
        continue;
      }
      auto mag = b.mag_filter == TextureFilter::kUseFetchConst ? f.mag_filter : b.mag_filter;
      auto min = b.min_filter == TextureFilter::kUseFetchConst ? f.min_filter : b.min_filter;
      auto mip = b.mip_filter == TextureFilter::kUseFetchConst ? f.mip_filter : b.mip_filter;
      // Mirrors the pinned D3D12 GetSamplerParameters/WriteSampler.
      D3D12_SAMPLER_DESC s{};
      s.Filter = D3D12_ENCODE_BASIC_FILTER(min == TextureFilter::kLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
          mag == TextureFilter::kLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
          mip == TextureFilter::kLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
      ClampMode cx, cy, cz;
      rex::xenos::GetClampModesForDimension(f, cx, cy, cz);
      s.AddressU = Clamp(cx); s.AddressV = Clamp(cy); s.AddressW = Clamp(cz);
      auto aniso = quality_.Anisotropy(std::min(b.aniso_filter == AnisoFilter::kUseFetchConst ? f.aniso_filter : b.aniso_filter, AnisoFilter::kMax161));
      s.MaxAnisotropy = 1;
      if (aniso != AnisoFilter::kDisabled) { s.Filter = D3D12_FILTER_ANISOTROPIC; s.MaxAnisotropy = 1u << (uint32_t(aniso) - 1); }
      s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      uint32_t lo, hi;
      rex::xenos::GetSubresourcesFromFetchConstant(f, nullptr, nullptr, nullptr, nullptr, nullptr, &lo, &hi);
      // The highest level is bounded by the bound resource itself.
      s.MinLOD = float(lo); s.MaxLOD = mip == TextureFilter::kBaseMap ? s.MinLOD + (aniso == AnisoFilter::kDisabled ? 0.25f : 0.0f) : FLT_MAX;
      const bool border = s.AddressU == D3D12_TEXTURE_ADDRESS_MODE_BORDER || s.AddressV == D3D12_TEXTURE_ADDRESS_MODE_BORDER ||
          s.AddressW == D3D12_TEXTURE_ADDRESS_MODE_BORDER;
      switch(border ? f.border_color : BorderColor::k_ABGR_Black) {
        case BorderColor::k_ABGR_White: for (float& c : s.BorderColor) c = 1; break;
        case BorderColor::k_ACBYCR_Black: s.BorderColor[0] = s.BorderColor[2] = 0.5f; break;
        case BorderColor::k_ACBCRY_Black: s.BorderColor[1] = s.BorderColor[2] = 0.5f; break;
        default: break;
      }
      if (border && f.force_bc_w_to_max) s.BorderColor[3] = 1.0f;
      const auto index = Sampler(s);
      indices.at(b.bindless_descriptor_index) = index;
      memo = {key, index, arena_serial_, true, s};
    }
  }
  auto& table = texture_tables_[shader.GetType() == rex::xenos::ShaderType::kPixel];
  const size_t bytes = indices.size() * sizeof(uint32_t);
  if (!table.address || table.bytes.size() != bytes || std::memcmp(table.bytes.data(), indices.data(), bytes)) {
    table.address = Constants(indices.data(), bytes);
    const auto* source = reinterpret_cast<const uint8_t*>(indices.data());
    table.bytes.assign(source, source + bytes);
  }
  tables.indices = table.address;
  return tables;
}
static_assert(sizeof(D3D12_SAMPLER_DESC) == 13 * 4, "sampler key covers every byte of the description");
size_t D3D12Render::TextureViewKeyHash::operator()(const TextureViewKey& key) const {
  return size_t(XXH3_64bits(key.data(), sizeof(key)));
}
uint32_t D3D12Render::TextureView(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& view) {
  TextureViewKey key{};
  std::memcpy(key.data(), &resource, sizeof(resource));
  std::memcpy(reinterpret_cast<uint8_t*>(key.data()) + sizeof(resource), &view, sizeof(view));
  auto [it, inserted] = arena_texture_views_.try_emplace(key, 0);
  if (!inserted) {
    if (stats_enabled_) ++texture_view_reuses_;
    return it->second;
  }
  it->second = Views(1);
  device_->CreateShaderResourceView(resource, &view, Cpu(it->second));
  // Keep the resource alive even if its content-cache entry is evicted. This
  // also prevents pointer reuse from aliasing a descriptor in the same arena.
  if (resource) transient_.emplace_back(resource);
  if (stats_enabled_) ++texture_views_;
  return it->second;
}
size_t D3D12Render::SamplerKeyHash::operator()(const SamplerKey& key) const {
  return size_t(XXH3_64bits(key.data(), sizeof(key)));
}
uint32_t D3D12Render::Sampler(const D3D12_SAMPLER_DESC& s) {
  // A descriptor written earlier in this arena with identical bytes samples
  // identically and lives until the same fence; reuse its index.
  SamplerKey key; std::memcpy(key.data(), &s, sizeof(s));
  auto [it, inserted] = arena_samplers_.try_emplace(key, 0);
  if (!inserted) { if (stats_enabled_) ++sampler_reuses_; return it->second; }
  it->second = Samplers(1);
  device_->CreateSampler(&s, Cpu(it->second, true));
  return it->second;
}
void D3D12Render::SetTextureTables(const TextureTables& tables, unsigned root) {
  if (tables.indices) cmd_.SetGraphicsRootConstantBufferView(root, tables.indices);
}
void D3D12Render::TextureWatch(void*, void* data, uint64_t argument, bool) {
  // Under mirror_->Lock(); the fired watch is already retired.
  auto* entry = static_cast<CachedTexture*>(data);
  std::atomic_ref(entry->outdated).store(true, std::memory_order_relaxed);
  entry->watches[argument] = nullptr;
}
void D3D12Render::Unwatch(CachedTexture& entry) {
  auto lock = mirror_->Lock();
  for (auto& watch : entry.watches) { mirror_->Unwatch(watch); watch = nullptr; }
}
void D3D12Render::LoadTextureGpu(const TextureLoadPlan& plan, ID3D12Resource* texture, const ScaledSource* scaled) {
  if (!load_root_) load_root_ = CreateTextureLoadRoot(device_);
  auto& pipeline = (scaled ? load_pipelines_scaled_ : load_pipelines_)[size_t(plan.shader)];
  if (!pipeline.valid()) {
    const auto code = TextureLoadBytecode(plan.shader, scaled != nullptr);
    pipeline = ComputePSO(load_root_.Get(), code.pShaderBytecode, code.BytecodeLength);
  }
  // Scratch regions live until the submission's fence (reset in Flush).
  const uint64_t need = (plan.scratch_bytes + 65535) & ~uint64_t(65535);
  Scratch* scratch = nullptr;
  for (auto& s : scratch_) if (s.size - s.used >= need) { scratch = &s; break; }
  if (!scratch) {
    const uint64_t size = std::max<uint64_t>(need, 64ull << 20);
    scratch_.push_back({Buffer(size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
        size, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
    scratch = &scratch_.back();
  }
  const uint64_t offset = scratch->used; scratch->used += need;
  Transition(scratch->buffer.Get(), scratch->state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  const unsigned v = Views(4);
  const bool raw = plan.shader == LoadShader::kDepthUnorm;
  D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
  srv.Format = raw ? DXGI_FORMAT_R32_TYPELESS : UintPow2Format(plan.source_bpe_log2);
  if (raw) srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER; srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  D3D12_GPU_DESCRIPTOR_HANDLE base_source{}, mip_source{};
  if (scaled) {
    // Scaled kernels address from the view start (guest_offset 0 is the base
    // or mip page), as in the pinned D3D12TextureCache.
    const uint32_t area = scale_x_ * scale_y_;
    auto view = [&](uint32_t address, uint32_t bytes, unsigned slot) {
      const auto window = UseScaled(address, bytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      srv.Buffer.FirstElement = window.offset >> plan.source_bpe_log2;
      srv.Buffer.NumElements = UINT((uint64_t(bytes) * area) >> plan.source_bpe_log2);
      device_->CreateShaderResourceView(window.resource, &srv, Cpu(v + slot));
      return Gpu(v + slot);
    };
    if (scaled->base_bytes) base_source = view(scaled->base, scaled->base_bytes, 2);
    if (scaled->mip_bytes) mip_source = view(scaled->mip, scaled->mip_bytes, 3);
  } else {
    Transition(memory_.Get(), memory_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    srv.Buffer.NumElements = UINT(0x20000000u >> plan.source_bpe_log2);
    device_->CreateShaderResourceView(memory_.Get(), &srv, Cpu(v));
  }
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
  uav.Format = raw ? DXGI_FORMAT_R32_TYPELESS : UintPow2Format(plan.dest_bpe_log2);
  if (raw) uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
  uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav.Buffer.NumElements = UINT(scratch->size >> plan.dest_bpe_log2);
  device_->CreateUnorderedAccessView(scratch->buffer.Get(), nullptr, &uav, Cpu(v + 1));
  ID3D12DescriptorHeap* heaps[]{views_.Get(), samplers_.Get()}; cmd_.SetDescriptorHeaps(2, heaps);
  cmd_.SetComputeRootSignature(load_root_.Get()); cmd_.SetPipelineState(pipeline, &pipeline);
  cmd_.SetComputeRootDescriptorTable(1, Gpu(v)); cmd_.SetComputeRootDescriptorTable(2, Gpu(v + 1));
  if (scaled) RecordTextureLoad(cmd_, plan, offset, scratch->buffer.Get(), texture, base_source, mip_source);
  else RecordTextureLoad(cmd_, plan, offset, scratch->buffer.Get(), texture);
  scratch->state = D3D12_RESOURCE_STATE_COPY_SOURCE;
}
}
