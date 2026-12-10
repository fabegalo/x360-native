#include "../quality/settings.h"
#include "d3d12_scanout.h"
#include "scanout_source.h"
#include <gpu/xenos/host/d3d12/d3d12_presenter.h>
#include <rex/chrono/frame_layout.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

namespace x360n::native {
std::unique_ptr<ScanoutBackend> CreateD3D12Scanout(rex::gpu::GraphicsProvider& provider, const rex::gpu::XenosSettings& settings, rex::IPhysicalWriteWatch& watch) {
  return std::make_unique<D3D12Scanout>(static_cast<rex::gpu::d3d12::D3D12Provider&>(provider), settings, watch);
}
namespace {
void Check(HRESULT hr, const char* operation) {
  if (FAILED(hr)) throw std::runtime_error(std::string("Native D3D12: ") + operation +
                                         " HRESULT=" + std::to_string(uint32_t(hr)));
}
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
  return b;
}
}
D3D12Scanout::D3D12Scanout(rex::gpu::d3d12::D3D12Provider& provider, const rex::gpu::XenosSettings& settings, rex::IPhysicalWriteWatch& watch) : provider_(provider), settings_(settings), watch_(watch) {
  auto* device = provider_.GetDevice();
  D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER parameters[5]{};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  parameters[0].Descriptor = {0, 0};
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  parameters[1].Descriptor = {1, 0};
  parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  parameters[2].DescriptorTable = {1, &range};
  parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[3].Constants = {0, 0, 24};
  parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
  parameters[4].Descriptor = {2, 0};
  D3D12_ROOT_SIGNATURE_DESC desc{5, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  Ptr<ID3DBlob> blob, errors;
  Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "root signature");
  Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_)), "create root signature");
  blob.Reset();
  const auto hr = D3DCompile(kScanoutSource, sizeof(kScanoutSource) - 1, "native-scanout", nullptr,
      nullptr, "main", "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &blob, &errors);
  if (FAILED(hr) && errors) throw std::runtime_error(std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
  Check(hr, "compile scanout");
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
  pso.pRootSignature = root_.Get();
  pso.CS = {blob->GetBufferPointer(), blob->GetBufferSize()};
  Check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline_)), "scanout pipeline");
  D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  Check(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&descriptors_)), "descriptor heap");
  Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "fence");
  for (auto& slot : slots_) {
    Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)), "allocator");
    Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.list)), "list");
    Check(slot.list->Close(), "close initial list");
  }
  event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!event_) throw std::runtime_error("Native: cannot create fence event");
}
D3D12Scanout::~D3D12Scanout() {
  // Owner drains before destruction. Never throw from teardown.
  if (event_) CloseHandle(event_);
}
void D3D12Scanout::Wait(uint64_t serial) {
  if (!serial) return;
  const auto completed = fence_->GetCompletedValue();
  if (completed == UINT64_MAX) throw std::runtime_error("Native: D3D12 device removed");
  if (completed >= serial) return;
  Check(fence_->SetEventOnCompletion(serial, event_), "fence notification");
  const DWORD limit = std::max<DWORD>(1000, GetNativeSettings().gpu_timeout_ms.Get());
  if (WaitForSingleObject(event_, limit) != WAIT_OBJECT_0)
    throw std::runtime_error("Native: scanout GPU fence exceeded " + std::to_string(limit) + " ms");
  Check(provider_.GetDevice()->GetDeviceRemovedReason(), "device status");
}
void D3D12Scanout::Drain() { if (render_) render_->Flush(D3D12Render::kFlushDrain); Wait(serial_); }
void D3D12Scanout::InitializeShaderStorage(const std::filesystem::path& root, uint32_t title_id) {
  pipeline_directory_ = root / "native-d3d12-pso-v1" / std::to_string(title_id);
  if (render_) render_->SetPipelineDirectory(pipeline_directory_);
}
D3D12Render& D3D12Scanout::Render() {
  if (!render_) {
    render_ = std::make_unique<D3D12Render>(provider_, settings_, watch_);
    render_->SetPipelineDirectory(pipeline_directory_);
  }
  return *render_;
}
rex::gpu::Shader* D3D12Scanout::LoadShader(rex::xenos::ShaderType type, const uint32_t* data, uint32_t count) {
  return Render().shaders.Load(type, data, count);
}
SampleCounts D3D12Scanout::ReadSampleCounts(bool counting_after) {
  return Render().ReadSampleCounts(counting_after);
}
void D3D12Scanout::Draw(const rex::xenos::RegisterFile& regs, rex::IPhysicalMemory& memory, rex::gpu::Shader* vs, rex::gpu::Shader* ps,
    rex::xenos::PrimitiveType primitive, uint32_t count, const DrawIndices* indices, DrawPurpose purpose) {
  Render().Draw(regs, memory, vs, ps, primitive, count, indices, purpose);
}
void D3D12Scanout::SetSampleCounts(const SampleCounts& counts, bool visibility_only) {
  Render().SetSampleCounts(counts, visibility_only);
}
void D3D12Scanout::Resolve(const rex::xenos::RegisterFile& regs, rex::IPhysicalMemory& memory) {
  Render().Resolve(regs, memory);
}
D3D12_GPU_VIRTUAL_ADDRESS D3D12Scanout::FinishGuestFrame(const ScanoutTexture& input_texture, ScanoutTexture& t) {
  if (!render_) return 0;
  render_->CountPresent();
  render_->CompleteGuestWrites(kGuestSyncPresent, 0xFF);
  // Recorded before the presenting submission: the scanout list reads it next on this queue.
  const auto scaled = render_->PrepareScanout(input_texture, t);
  render_->Flush(D3D12Render::kFlushPresent);
  render_->EndFrame();
  return scaled;
}
void D3D12Scanout::CompleteFrame(const ScanoutTexture& texture, const void*) {
  ScanoutTexture output = texture;
  FinishGuestFrame(texture, output);
}
BackendCounters D3D12Scanout::Counters() {
  if (!render_) return {};
  const auto p = render_->performance();
  BackendCounters c;
  c.submissions = p.submissions;
  // Fence waits and GPU timestamps are measured only with native_stats.
  c.measured = render_->stats_enabled();
  c.fence_waits = p.waits;
  c.fence_wait_ns = p.wait_ns;
  c.gpu_timed = c.measured && p.gpu_frequency;
  c.gpu_busy_ns = c.gpu_timed ? uint64_t(double(p.gpu_ticks) * 1e9 / double(p.gpu_frequency)) : 0;
  return c;
}
void D3D12Scanout::Present(rex::gpu::Presenter& presenter, const ScanoutTexture& input_texture,
                         const void* input_pixels, const uint32_t* lut, const ScanoutOverlay* overlay,
                         const void* overlay_pixels, ScanoutPostEffect post_effect) {
  ScanoutTexture t = input_texture;
  const D3D12_GPU_VIRTUAL_ADDRESS scaled = FinishGuestFrame(input_texture, t);
  const auto display_aspect = rex::chrono::FrameLayout::DisplayAspect();
  const uint32_t aspect_x = display_aspect.x ? display_aspect.x : input_texture.width;
  const uint32_t aspect_y = display_aspect.y ? display_aspect.y : input_texture.height;
  const unsigned index = unsigned(serial_ % slots_.size());
  auto& slot = slots_[index];
  Wait(slot.serial);
  auto* device = provider_.GetDevice();
  const bool fxaa = post_effect != ScanoutPostEffect::kNone;
  if (fxaa && !fxaa_) fxaa_ = std::make_unique<D3D12Fxaa>(device);
  const uint64_t lut_offset = (uint64_t(t.bytes) + 255) & ~255ull;
  const uint32_t lut_bytes = (t.rgb10 ? 128 * 3 : 256) * sizeof(uint32_t);
  const uint64_t overlay_offset = (lut_offset + lut_bytes + 255) & ~255ull;
  const uint64_t required = overlay_offset + (overlay ? overlay->surface.bytes : 0);
  if (slot.capacity < required) {
    slot.upload.Reset();
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = required;
    desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&slot.upload)), "upload buffer");
    slot.capacity = required;
  }
  void* mapped = nullptr; D3D12_RANGE read_range{};
  Check(slot.upload->Map(0, &read_range, &mapped), "map upload");
  if (!scaled) std::memcpy(mapped, input_pixels, t.bytes);
  std::memcpy(static_cast<uint8_t*>(mapped) + lut_offset, lut, lut_bytes);
  if (overlay && render_) render_->DeliverGuestWrites(overlay->surface.address, overlay->surface.bytes);
  if (overlay) std::memcpy(static_cast<uint8_t*>(mapped) + overlay_offset, overlay_pixels, overlay->surface.bytes);
  slot.upload->Unmap(0, nullptr);
  if (!presenter.RefreshGuestOutput(t.width, t.height, aspect_x, aspect_y,
      [&](rex::gpu::Presenter::GuestOutputRefreshContext& context) {
    using Presenter = rex::gpu::d3d12::D3D12Presenter;
    context.SetIs8bpc(!t.rgb10);
    auto* output = static_cast<Presenter::D3D12GuestOutputRefreshContext&>(context).GetResourceUAVCapable();
    Check(slot.allocator->Reset(), "reset allocator");
    Check(slot.list->Reset(slot.allocator.Get(), pipeline_.Get()), "reset list");
    auto cpu = descriptors_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = descriptors_->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += index * provider_.GetViewDescriptorSize();
    gpu.ptr += index * provider_.GetViewDescriptorSize();
    auto* gamma_output = fxaa ? fxaa_->Begin(index, t.width, t.height, slot.list.Get()) : output;
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    view.Format = fxaa ? D3D12Fxaa::kFormat : Presenter::kGuestOutputFormat; view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(gamma_output, nullptr, &view, cpu);
    auto before = Transition(output, Presenter::kGuestOutputInternalState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!fxaa) slot.list->ResourceBarrier(1, &before);
    ID3D12DescriptorHeap* heaps[] = {descriptors_.Get()};
    slot.list->SetDescriptorHeaps(1, heaps);
    slot.list->SetComputeRootSignature(root_.Get());
    slot.list->SetComputeRootShaderResourceView(0, scaled ? scaled : slot.upload->GetGPUVirtualAddress());
    slot.list->SetComputeRootShaderResourceView(1, slot.upload->GetGPUVirtualAddress() + lut_offset);
    slot.list->SetComputeRootDescriptorTable(2, gpu);
    // Without a plane the overlay view aliases the title bytes and is never read.
    slot.list->SetComputeRootShaderResourceView(4, slot.upload->GetGPUVirtualAddress() + (overlay ? overlay_offset : 0));
    uint32_t constants[24] = {t.width, t.height, t.pitch, t.tiled, t.endian, t.swizzle, t.rgb10, uint32_t(fxaa)};
    if (overlay) {
      const auto& o = *overlay;
      const float scale[] = {float(o.display_width) / float(t.width), float(o.display_height) / float(t.height)};
      const uint32_t plane[] = {1, o.surface.width, o.surface.height, o.surface.pitch,
          o.surface.tiled, o.surface.endian, o.surface.swizzle, o.surface.rgb10,
          o.x, o.y, o.right, o.bottom, o.offset_x, o.offset_y};
      std::memcpy(constants + 8, plane, sizeof(plane));
      std::memcpy(constants + 22, scale, sizeof(scale));
    }
    slot.list->SetComputeRoot32BitConstants(3, 24, constants, 0);
    slot.list->Dispatch((t.width + 7) / 8, (t.height + 7) / 8, 1);
    if (fxaa) fxaa_->Apply(index, slot.list.Get(), output, Presenter::kGuestOutputFormat, Presenter::kGuestOutputInternalState, post_effect == ScanoutPostEffect::kFxaaExtreme);
    auto after = Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Presenter::kGuestOutputInternalState);
    if (!fxaa) slot.list->ResourceBarrier(1, &after);
    Check(slot.list->Close(), "close scanout list");
    ID3D12CommandList* lists[] = {slot.list.Get()};
    provider_.GetDirectQueue()->ExecuteCommandLists(1, lists);
    Check(provider_.GetDirectQueue()->Signal(fence_.Get(), ++serial_), "signal scanout fence");
    slot.serial = serial_;
    return true;
  })) throw std::runtime_error("Native: presenter rejected guest frame");
}
}
