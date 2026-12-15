#include "../../src/gpu_probe_app.h"
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/heap.h>
#include <rex/ppc/image.h>
#include <rex/logging/log_category.h>
#include <rex/string/text.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/register.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/ucode.h>
#include <rex/xenos/fetch.h>
#include <gpu/xenos/xenos_graphics_driver_base.h>
#include <gpu/xenos/command_processor.h>
#include <gpu/xenos/host/d3d12/d3d12_provider.h>
#if X360N_PROBE_HAS_VULKAN
#include <gpu/xenos/host/vulkan/vulkan_provider.h>
#endif
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <iostream>
#include <fstream>
#include <cmath>
#include <wincodec.h>
#include <wrl/client.h>
using namespace rex::gpu;
using namespace rex::xenos;
namespace xenos=rex::xenos;
namespace texture_util=rex::xenos;
namespace {
void Require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
#if X360N_PROBE_HAS_VULKAN
// The real driver still compiles every requested pipeline. Observe only the
// cache argument, after setup and before any guest commands are submitted.
struct DriverCacheProbe {
  inline static PFN_vkCreateGraphicsPipelines original = nullptr;
  inline static std::atomic<uint32_t> calls{0}, uncached{0};
  static VKAPI_ATTR VkResult VKAPI_CALL Create(VkDevice device, VkPipelineCache cache,
      uint32_t count, const VkGraphicsPipelineCreateInfo* info,
      const VkAllocationCallbacks* allocator, VkPipeline* pipelines) {
    // This fixture draws depth-only with a guest vertex shader. Ignore the
    // internal color/transfer pipelines created lazily by the render target cache.
    for (uint32_t i = 0; i < count; ++i) {
      if (info[i].stageCount != 1 || info[i].pStages[0].stage != VK_SHADER_STAGE_VERTEX_BIT) continue;
      calls.fetch_add(1, std::memory_order_relaxed);
      if (!cache) uncached.fetch_add(1, std::memory_order_relaxed);
    }
    return original(device, cache, count, info, allocator, pipelines);
  }
  static void Install(rex::gpu::XenosGraphicsDriverBase& gpu) {
    auto& device = *static_cast<rex::gpu::vulkan::VulkanProvider*>(gpu.GetProvider())->GetVulkanDevice();
    auto& functions = const_cast<rex::gpu::vulkan::VulkanDevice::Functions&>(device.GetFunctions());
    original = functions.vkCreateGraphicsPipelines;
    calls = 0; uncached = 0;
    functions.vkCreateGraphicsPipelines = Create;
  }
};
#endif
uint32_t Packet(uint32_t op, uint32_t count) { return 0xc0000000 | ((count - 1) << 16) | (op << 8); }
void WritePNG(const std::filesystem::path& path, const rex::gpu::RawImage& image) {
  using Microsoft::WRL::ComPtr;
  auto check = [](HRESULT hr) { Require(SUCCEEDED(hr), "WIC PNG encoding"); };
  ComPtr<IWICImagingFactory> factory;
  check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)));
  ComPtr<IWICStream> stream; check(factory->CreateStream(&stream));
  check(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE));
  ComPtr<IWICBitmapEncoder> encoder; check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder));
  check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache));
  ComPtr<IWICBitmapFrameEncode> frame; check(encoder->CreateNewFrame(&frame, nullptr));
  check(frame->Initialize(nullptr)); check(frame->SetSize(image.width, image.height));
  auto format = GUID_WICPixelFormat24bppBGR; check(frame->SetPixelFormat(&format));
  Require(format == GUID_WICPixelFormat24bppBGR, "WIC pixel format");
  std::vector<uint8_t> bgr(image.width * image.height * 3);
  for (unsigned y = 0; y < image.height; ++y) for (unsigned x = 0; x < image.width; ++x)
    for (unsigned c = 0; c < 3; ++c)
      bgr[(y * image.width + x) * 3 + c] = image.data[y * image.stride + x * 4 + 2 - c];
  check(frame->WritePixels(image.height, image.width * 3, UINT(bgr.size()), bgr.data()));
  check(frame->Commit()); check(encoder->Commit());
}
double ProcessCpuMs() {
  FILETIME created, exited, kernel, user;
  Require(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user), "process CPU time");
  auto ticks = [](const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
  return double(ticks(kernel) + ticks(user)) / 10000.0;
}
double ThreadCpuMs() {
  FILETIME created, exited, kernel, user;
  Require(GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user), "thread CPU time");
  auto ticks = [](const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
  return double(ticks(kernel) + ticks(user)) / 10000.0;
}
// CPU of every thread but this one, which only polls the completion marker.
double WorkerCpuMs() { return ProcessCpuMs() - ThreadCpuMs(); }
// Holds the settings registry lock while an owner serializes its retiring value,
// so a draw path that still looks settings up by name blocks.
struct RegistryGate {
  std::mutex mutex;
  std::condition_variable changed;
  bool armed = false, held = false, released = false;
  std::thread holder;
  rex::SettingOwner owner{"x360n_probe"};
  struct GateSetting final : rex::SettingBase {
    RegistryGate& gate;
    GateSetting(rex::SettingOwner& owner, RegistryGate& gate)
        : SettingBase(owner,"registry_gate",rex::SettingType::kString,"Diagnostic registry lock holder"),gate(gate) {}
    rex::Result<void> Commit(rex::SettingLayer layer, std::string_view, CommitKind kind) override {
      REX_TRY_VOID(Admit(layer, kind));
      if (FinishCommit(layer, kind, true, true)) {
        AdvanceGeneration();
        Notify();
      }
      return rex::Ok();
    }
    rex::SettingEntry ReadEntry() const override { return {GetLayer(), Render()}; }
    void WaitForCommit() const override {}  // Only Register writes this diagnostic setting.
    std::string RenderDefault() const override { return {}; }
    std::string Render() const override {
      std::unique_lock lock(gate.mutex);
      if(gate.armed) {
        gate.held=true;gate.changed.notify_all();
        gate.changed.wait_for(lock,std::chrono::seconds(6),[&]{return gate.released;});
      }
      return "armed";
    }
  } flag{owner,*this};
  void Register() {
    Require(bool(REX_SETTINGS().Register(owner)),"register diagnostic setting");
    Require(bool(flag.SetText(rex::SettingLayer::kRuntime,"armed")),"arm diagnostic setting");
  }
  void Hold() {
    { std::lock_guard lock(mutex); armed = true; }
    holder = std::thread([this] { REX_SETTINGS().Unregister(owner); });
    std::unique_lock lock(mutex);
    Require(changed.wait_for(lock, std::chrono::seconds(5), [&] { return held; }), "registry gate held");
  }
  void Release() {
    { std::lock_guard lock(mutex); released = true; armed = false; }
    changed.notify_all();
    if (holder.joinable()) holder.join();
  }
};
// Timestamps on the direct queue both D3D12 backends submit to. A mark runs
// once every earlier submission on the queue has, so the span between two
// marks covers the backend's GPU work in between, plus any time the queue
// sat empty waiting for it.
struct QueueTimestamps {
  template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
  ID3D12CommandQueue* queue = nullptr;
  Ptr<ID3D12QueryHeap> heap; Ptr<ID3D12Resource> readback; Ptr<ID3D12Fence> fence;
  Ptr<ID3D12CommandAllocator> allocators[2]; Ptr<ID3D12GraphicsCommandList> lists[2];
  uint64_t frequency = 0;
  explicit QueueTimestamps(rex::gpu::d3d12::D3D12Provider& provider) : queue(provider.GetDirectQueue()) {
    auto check = [](HRESULT hr) { Require(SUCCEEDED(hr), "queue timestamp setup"); };
    auto* device = provider.GetDevice();
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
    check(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&heap)));
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 16; rd.Height = 1;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    for (unsigned i = 0; i < 2; ++i) {
      check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
      check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), nullptr, IID_PPV_ARGS(&lists[i])));
    }
    check(queue->GetTimestampFrequency(&frequency));
  }
  void Mark(unsigned i) {
    auto& list = lists[i];
    list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
    if (i == 1) list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, readback.Get(), 0);
    Require(SUCCEEDED(list->Close()), "queue timestamp list");
    ID3D12CommandList* lists_to_run[]{list.Get()};
    queue->ExecuteCommandLists(1, lists_to_run);
    Require(SUCCEEDED(queue->Signal(fence.Get(), i + 1)), "queue timestamp signal");
  }
  double SpanMs() {
    if (fence->GetCompletedValue() < 2) {
      HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      Require(event && SUCCEEDED(fence->SetEventOnCompletion(2, event)), "queue timestamp wait");
      const bool done = WaitForSingleObject(event, 10000) == WAIT_OBJECT_0;
      CloseHandle(event);
      Require(done, "queue timestamp timeout");
    }
    void* mapped; D3D12_RANGE range{0, 16};
    Require(SUCCEEDED(readback->Map(0, &range, &mapped)), "queue timestamp map");
    uint64_t ticks[2]; std::memcpy(ticks, mapped, sizeof(ticks));
    D3D12_RANGE none{}; readback->Unmap(0, &none);
    return double(ticks[1] - ticks[0]) * 1000.0 / double(frequency);
  }
};
enum class ReplayMode { kSingle, kStress, kTiming, kRegistryLocked, kInterleaved, kSystemResolve };
void ReplayDraw(rex::gpu::XenosGraphicsDriverBase& gpu, rex::kernel::GuestAddressSpace& memory,
                const std::filesystem::path& input, const std::filesystem::path& output,
                ReplayMode replay, RegistryGate* gate = nullptr, QueueTimestamps* queue_timestamps = nullptr) {
  const unsigned repetitions = replay == ReplayMode::kStress ? 4096 : 1;
  auto read = [&](const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    Require(bool(in), "snapshot file");
    return std::vector<char>(std::istreambuf_iterator<char>(in), {});
  };
  auto regs_bytes = read(input / "registers.bin");
  uint32_t regs[RegisterFile::kRegisterCount];
  Require(regs_bytes.size() == sizeof(regs), "snapshot registers");
  std::memcpy(regs, regs_bytes.data(), regs_bytes.size());
  unsigned primitive = 0, count = 0, indexed = 0;
  std::ifstream draw_info(input / "draw.txt");
  Require(bool(draw_info >> primitive >> count >> indexed), "snapshot draw metadata");
  Require(!indexed, "isolated probe currently requires non-indexed draw");
  std::vector<std::pair<uint32_t, std::vector<char>>> ranges;
  std::vector<bool> pages(0x20000000 / 65536);
  for (const auto& file : std::filesystem::directory_iterator(input)) {
    const auto name = file.path().filename().string();
    if (!name.starts_with("memory-")) continue;
    uint32_t address = uint32_t(std::stoul(name.substr(7)));
    auto bytes = read(file.path());
    Require(uint64_t(address) + bytes.size() <= 0x20000000, "snapshot memory bounds");
    for (size_t p = address >> 16; p < (address + bytes.size() + 65535) >> 16; ++p) pages[p] = true;
    ranges.emplace_back(address, std::move(bytes));
  }
  for (unsigned p = 0; p < pages.size();) {
    if (!pages[p]) { ++p; continue; }
    unsigned end = p + 1; while (end < pages.size() && pages[end]) ++end;
    const uint32_t address = 0xA0000000u + (p << 16);
    Require(memory.LookupHeap(address)->AllocFixed(address, (end - p) << 16, 65536,
        rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite), "snapshot allocation");
    p = end;
  }
  for (const auto& [address, bytes] : ranges)
    std::memcpy(memory.TranslatePhysical(address), bytes.data(), bytes.size());
  constexpr unsigned width = 1280, height = 720;
  const auto image = memory.SystemHeapAlloc(width * 736 * 4, 4096, rex::kernel::kSystemHeapPhysical);
  const auto ring = memory.SystemHeapAlloc(262144, 4096, rex::kernel::kSystemHeapPhysical);
  const auto done = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  const auto vertices = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  Require(image && ring && done && vertices, "replay allocations");
  std::vector<uint32_t> words;
  auto set = [&](unsigned index, uint32_t value) { words.insert(words.end(), {index, value}); };
  // Rendering state and constants only; avoid MMIO side effects from other registers.
  for (unsigned index = 0x2000; index < 0x5000; ++index) set(index, regs[index]);
  for (unsigned stage = 0; stage < 2; ++stage) {
    const auto bytes = read(input / (stage ? "ps.bin" : "vs.bin"));
    Require(bytes.size() % 4 == 0, "snapshot shader alignment");
    words.insert(words.end(), {Packet(PM4_IM_LOAD_IMMEDIATE, unsigned(bytes.size()/4 + 2)), stage, uint32_t(bytes.size()/4)});
    for (size_t i = 0; i < bytes.size(); i += 4) { uint32_t w; std::memcpy(&w, bytes.data()+i, 4); words.push_back(w); }
  }
  reg::VGT_DRAW_INITIATOR draw{};
  draw.prim_type = PrimitiveType(primitive); draw.source_select = SourceSelect::kAutoIndex; draw.num_indices = count;
  // Ring segments kicked one at a time, each retired by its own MEM_WRITE marker.
  struct Kick { size_t end; uint32_t marker; unsigned draws; };
  std::vector<Kick> kicks;
  auto end_kick = [&](unsigned draws) {
    const uint32_t value = uint32_t(kicks.size() + 1);
    words.insert(words.end(), {Packet(PM4_MEM_WRITE, 2), memory.GetPhysicalAddress(done), value});
    kicks.push_back({words.size(), value, draws});
  };
  auto add_draws = [&](unsigned count) {
    for (unsigned n = 0; n < count; ++n) words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
  };
  constexpr unsigned kTimingSegments = 4, kTimingDraws = 2048, kLockedDraws = 4096, kInterleavedDraws = 32;
  // Resolves the draw's color target to an independently allocated framebuffer.
  const float xy[]{0, 0, float(width), 0, 0, float(height)};
  std::memcpy(memory.TranslateVirtual(vertices), xy, sizeof(xy));
  auto resolve_into = [&](std::vector<uint32_t>& out, uint32_t dest, uint32_t copy_control) {
    auto put = [&](unsigned index, uint32_t value) { out.insert(out.end(), {index, value}); };
    VertexFetch vf{}; vf.type = FetchConstantType::kVertex;
    vf.address = memory.GetPhysicalAddress(vertices) >> 2; vf.size = 6; vf.endian = Endian::kNone;
    put(uint32_t(Register::SHADER_CONSTANT_FETCH_00_0), vf.dword_0);
    put(uint32_t(Register::SHADER_CONSTANT_FETCH_00_1), vf.dword_1);
    reg::RB_MODECONTROL mode{}; mode.edram_mode = EDRAMMode::kCopy; put(uint32_t(Register::RB_MODECONTROL), mode.value);
    put(uint32_t(Register::PA_SC_WINDOW_OFFSET), 0); put(uint32_t(Register::PA_SC_WINDOW_SCISSOR_TL), 0x80000000);
    put(uint32_t(Register::PA_SC_WINDOW_SCISSOR_BR), width | (height << 16));
    put(uint32_t(Register::RB_COPY_DEST_BASE), memory.GetPhysicalAddress(dest));
    put(uint32_t(Register::RB_COPY_DEST_PITCH), width | (height << 16));
    put(uint32_t(Register::RB_COPY_DEST_INFO), uint32_t(TextureFormat::k_2_10_10_10) << 7);
    put(uint32_t(Register::RB_COPY_CONTROL), copy_control);
    reg::VGT_DRAW_INITIATOR rect = draw; rect.prim_type = PrimitiveType::kRectangleList; rect.num_indices = 3;
    out.insert(out.end(), {Packet(PM4_DRAW_INDX_2, 1), rect.value});
  };
  auto resolve = [&](uint32_t dest, uint32_t copy_control) { resolve_into(words, dest, copy_control); };
  const uint32_t frame_bytes = width * 736 * 4;
  uint32_t system_dest = 0, system_fence = 0;
  if (replay == ReplayMode::kTiming) {
    add_draws(1); end_kick(1);  // Shader translation and pipeline creation stay outside the timed segments.
    for (unsigned s = 0; s < kTimingSegments; ++s) { add_draws(kTimingDraws); end_kick(kTimingDraws); }
  } else if (replay == ReplayMode::kRegistryLocked) {
    add_draws(1); end_kick(1);
    add_draws(kLockedDraws); end_kick(kLockedDraws);
  } else if (replay == ReplayMode::kInterleaved) {
    // ROV draws around a resolve that clears the color target and around a
    // render target base moved over half of the same EDRAM range.
    const auto aux = memory.SystemHeapAlloc(width * 736 * 4, 4096, rex::kernel::kSystemHeapPhysical);
    Require(aux != 0, "interleaved resolve allocation");
    add_draws(1); end_kick(1);
    add_draws(kInterleavedDraws);
    set(uint32_t(Register::RB_COLOR_CLEAR), 0);
    reg::RB_COPY_CONTROL copy{}; copy.copy_command = CopyCommand(1); copy.color_clear_enable = 1;
    resolve(aux, copy.value);
    for (unsigned index : {uint32_t(Register::SHADER_CONSTANT_FETCH_00_0), uint32_t(Register::SHADER_CONSTANT_FETCH_00_1),
        uint32_t(Register::RB_MODECONTROL), uint32_t(Register::PA_SC_WINDOW_OFFSET), uint32_t(Register::PA_SC_WINDOW_SCISSOR_TL),
        uint32_t(Register::PA_SC_WINDOW_SCISSOR_BR)}) set(index, regs[index]);
    add_draws(kInterleavedDraws);
    reg::RB_COLOR_INFO moved; moved.value = regs[uint32_t(Register::RB_COLOR_INFO)];
    moved.color_base = (moved.color_base + 360) % 2048;
    set(uint32_t(Register::RB_COLOR_INFO), moved.value);
    add_draws(kInterleavedDraws);
    set(uint32_t(Register::RB_COLOR_INFO), regs[uint32_t(Register::RB_COLOR_INFO)]);
    add_draws(kInterleavedDraws);
  } else if (replay == ReplayMode::kSystemResolve) {
    // A system command buffer resolves the title's target, then title draws keep
    // the command processor busy: its completion fence must not become visible
    // before that resolve is in guest memory.
    system_dest = memory.SystemHeapAlloc(frame_bytes, 4096, rex::kernel::kSystemHeapPhysical);
    system_fence = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
    const auto list_buffer = memory.SystemHeapAlloc(65536, 4096, rex::kernel::kSystemHeapPhysical);
    Require(system_dest && system_fence && list_buffer, "system resolve allocations");
    add_draws(1); end_kick(1);
    std::vector<uint32_t> list;
    resolve_into(list, system_dest, 0x100000);
    for (size_t i = 0; i < list.size(); ++i)
      rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(list_buffer + uint32_t(i * 4)), list[i]);
    words.insert(words.end(), {Packet(PM4_XE_SYSTEM_COMMANDS, 10), memory.GetPhysicalAddress(list_buffer),
        uint32_t(list.size()), memory.GetPhysicalAddress(system_fence), 1, 0, 0, 0, 0, 0, 0});
    add_draws(kLockedDraws); end_kick(kLockedDraws);
  } else {
    add_draws(repetitions);
  }
  resolve(image, 0x100000);
  TextureFetch fetch{}; fetch.type = FetchConstantType::kTexture;
  fetch.dimension = DataDimension::k2DOrStacked; fetch.format = TextureFormat::k_2_10_10_10;
  fetch.base_address = memory.GetPhysicalAddress(image) >> 12; fetch.pitch = width / 32;
  fetch.size_2d.width = width - 1; fetch.size_2d.height = height - 1; fetch.swizzle = 0x688; fetch.tiled = true;
  const auto* raw_fetch = reinterpret_cast<const uint32_t*>(&fetch);
  for (unsigned i = 0; i < 6; ++i) set(uint32_t(Register::SHADER_CONSTANT_FETCH_00_0)+i, raw_fetch[i]);
  set(uint32_t(Register::DC_LUT_RW_MODE), 1); set(uint32_t(Register::DC_LUT_WRITE_EN_MASK), 7); set(uint32_t(Register::DC_LUT_RW_INDEX), 0);
  for (unsigned i = 0; i < 128; ++i) for (unsigned c = 0; c < 3; ++c) set(uint32_t(Register::DC_LUT_PWL_DATA), (i*512) | (512u<<16));
  words.insert(words.end(), {Packet(PM4_XE_SWAP, 4), kSwapSignature, memory.GetPhysicalAddress(image), width, height});
  end_kick(0);
  Require(words.size()*4 <= 262144, "replay ring capacity");
  for (size_t i = 0; i < words.size(); ++i)
    rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(ring+uint32_t(i*4)), words[i]);
  gpu.InitializeRingBuffer(memory.GetPhysicalAddress(ring), 15);
  auto* marker = memory.TranslateVirtual<volatile uint32_t*>(done);
  using clock = std::chrono::steady_clock;
  auto wait = [&](uint32_t value, clock::duration limit, bool spin) {
    const auto deadline = clock::now() + limit;
    while (*marker != value && clock::now() < deadline)
      spin ? std::this_thread::yield() : std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return *marker == value;
  };
  clock::time_point timed_start{};
  double timed_worker_cpu = 0;
  bool fence_seen_first = false;
  std::vector<uint8_t> at_fence;
  for (size_t k = 0; k < kicks.size(); ++k) {
    const Kick& kick = kicks[k];
    const bool locked = replay == ReplayMode::kRegistryLocked && k == 1;
    if (locked) gate->Hold();
    const double cpu_before = WorkerCpuMs();
    const auto start = clock::now();
    if (k == 1) {
      timed_start = start; timed_worker_cpu = cpu_before;
      if (queue_timestamps) queue_timestamps->Mark(0);
    }
    gpu.WriteRegister(uint32_t(Register::CP_RB_WPTR), uint32_t(kick.end));
    if (replay == ReplayMode::kSystemResolve && k == 1) {
      // Read the resolve destination the moment the guest could see the fence.
      auto* fence = memory.TranslateVirtual<volatile uint32_t*>(system_fence);
      const auto deadline = clock::now() + std::chrono::seconds(15);
      while (rex::memory::load_and_swap<uint32_t>(const_cast<uint32_t*>(fence)) != 1 &&
             *marker != kick.marker && clock::now() < deadline) std::this_thread::yield();
      fence_seen_first = rex::memory::load_and_swap<uint32_t>(const_cast<uint32_t*>(fence)) == 1 && *marker != kick.marker;
      at_fence.assign(memory.TranslateVirtual<const uint8_t*>(system_dest),
                      memory.TranslateVirtual<const uint8_t*>(system_dest) + frame_bytes);
    }
    bool retired = wait(kick.marker, locked ? std::chrono::seconds(3) : std::chrono::seconds(15),
                        replay == ReplayMode::kTiming);
    const double wall_ms = std::chrono::duration<double, std::milli>(clock::now() - start).count();
    const double cpu_ms = WorkerCpuMs() - cpu_before;
    if (locked) {
      gate->Release();
      std::cout << "registry_locked draws=" << kick.draws << " retired_while_locked=" << retired
                << " wall_ms=" << wall_ms << '\n';
      Require(retired, "non-memexport draws waited for the settings registry lock");
    }
    if (replay == ReplayMode::kTiming && k > 0 && kick.draws)
      std::cout << "segment=" << k << " draws=" << kick.draws << " wall_ms=" << wall_ms
                << " ns_per_draw=" << wall_ms * 1e6 / kick.draws << " worker_cpu_ms=" << cpu_ms << '\n';
    Require(retired, "isolated draw completion");
  }
  // The last kick ends after XE_SWAP, by which both backends submitted the
  // timed draws, the resolve and the swap; the capture's own work comes later.
  if (queue_timestamps) queue_timestamps->Mark(1);
  if (replay == ReplayMode::kSystemResolve) {
    // The title's final resolve of the same unchanged target is the reference.
    const bool matches = std::memcmp(at_fence.data(), memory.TranslateVirtual<const uint8_t*>(image), frame_bytes) == 0;
    std::cout << "system_resolve fence_before_draws_done=" << fence_seen_first << " resolve_visible_at_fence=" << matches << '\n';
    Require(fence_seen_first, "system command fence was not observed while title draws were pending");
    Require(matches, "system command fence became visible before its resolve reached guest memory");
  }
  rex::gpu::RawImage capture; Require(gpu.CaptureGuestOutput(capture), "isolated draw capture");
  if (replay == ReplayMode::kTiming) {
    // The capture needs the resolve, hence every timed draw, done on the GPU:
    // unlike the segment marker, this interval includes work still in flight.
    std::cout << "timed_to_capture_ms=" << std::chrono::duration<double, std::milli>(clock::now() - timed_start).count()
              << " timed_to_capture_worker_cpu_ms=" << WorkerCpuMs() - timed_worker_cpu << '\n';
    if (queue_timestamps) std::cout << "queue_gpu_span_ms=" << queue_timestamps->SpanMs() << '\n';
    // Cost of one registry query by name, the lookup a readback setting check makes.
    constexpr unsigned kQueries = 1000000;
    unsigned modified = 0;
    const auto start = clock::now();
    for (unsigned i = 0; i < kQueries; ++i) modified += ([] { const auto setting=REX_SETTINGS().Find("gpu.xenos.readback_memexport"); return setting && (*setting)->GetLayer()!=rex::SettingLayer::kDefault; })();
    std::cout << "registry_query_ns=" << std::chrono::duration<double, std::nano>(clock::now() - start).count() / kQueries
              << " modified=" << modified << '\n';
  }
  WritePNG(output / "draw.png", capture);
}
// Patches 0077 (D3D12) and 0145 (Vulkan): synthetic VS whose only vertex fetch
// (constant 90, invalid descriptor as in Forza) runs under !p0 after
// `setp_eq c127.x`. With c127.x = 0 the fetch never executes and the draw must
// not be rejected; the same draw with c127.x = 1 must still be, which proves
// that it reached the descriptor check and that no proof is cached across a
// constant update. Verdicts come from the backend's own log lines.
void PredicatedFetchDraws(rex::gpu::XenosGraphicsDriverBase& gpu, rex::kernel::GuestAddressSpace& memory,
                          const std::filesystem::path& output) {
  using namespace rex::xenos::ucode;
  auto exec = [](ControlFlowOpcode opcode, uint32_t address, uint32_t sequence, bool condition = false) {
    return address | (uint64_t(1) << 12) | (uint64_t(sequence) << 16) | (uint64_t(condition) << 42) |
           (uint64_t(opcode) << 44);
  };
  const uint64_t alloc_position = (uint64_t(AllocType::kVsPosition) << 41) | (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  std::vector<uint32_t> vs;
  auto pair = [&](uint64_t a, uint64_t b) {
    vs.insert(vs.end(), {uint32_t(a), uint32_t(a >> 32) | uint32_t(b << 16), uint32_t(b >> 16)});
  };
  pair(exec(ControlFlowOpcode::kExec, 2, 0), exec(ControlFlowOpcode::kCondExecPred, 3, 1));
  pair(alloc_position, exec(ControlFlowOpcode::kExecEnd, 4, 0));
  // setp_eq c127.x (scalar src3 constant, no register writes).
  vs.insert(vs.end(), {uint32_t(AluScalarOpcode::kSetpEq) << 26, 0x40, 127});
  // (!p0) vfetch_full r1.x___, r0.x, constant 90 (30 * 3 + 0), FMT_32_FLOAT, stride 1.
  vs.insert(vs.end(), {(1u << 12) | (1u << 19) | (30u << 20),
                       0xFF8u | (uint32_t(VertexFormat::k_32_FLOAT) << 16) | (1u << 31), 1});
  // max oPos, c0, c0.
  vs.insert(vs.end(), {62u | (1u << 15) | (0xFu << 16), 0, uint32_t(AluVectorOpcode::kMax) << 24});
  const auto ring = memory.SystemHeapAlloc(65536, 4096, rex::kernel::kSystemHeapPhysical);
  const auto done = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  Require(ring && done, "predicated fetch allocations");
  std::vector<uint32_t> words;
  auto set = [&](unsigned index, uint32_t value) { words.insert(words.end(), {index, value}); };
  reg::RB_MODECONTROL mode{}; mode.edram_mode = EDRAMMode::kDepthOnly; set(uint32_t(Register::RB_MODECONTROL), mode.value);
  reg::RB_SURFACE_INFO surface{}; surface.surface_pitch = 1280; set(uint32_t(Register::RB_SURFACE_INFO), surface.value);
  reg::SQ_PROGRAM_CNTL program{}; program.vs_num_reg = 3; set(uint32_t(Register::SQ_PROGRAM_CNTL), program.value);
  set(uint32_t(Register::SHADER_CONSTANT_000_X) + 3, 0x3F800000);
  set(uint32_t(Register::SHADER_CONSTANT_FETCH_00_0) + 90 * 2, 0x00000001);
  set(uint32_t(Register::SHADER_CONSTANT_FETCH_00_0) + 90 * 2 + 1, 0);
  words.insert(words.end(), {Packet(PM4_IM_LOAD_IMMEDIATE, unsigned(vs.size() + 2)), 0, uint32_t(vs.size())});
  words.insert(words.end(), vs.begin(), vs.end());
  reg::VGT_DRAW_INITIATOR draw{};
  draw.prim_type = PrimitiveType::kTriangleList; draw.source_select = SourceSelect::kAutoIndex; draw.num_indices = 3;
  std::vector<size_t> kicks;
  for (uint32_t c127 : {0u, 0x3F800000u}) {
    set(uint32_t(Register::SHADER_CONSTANT_000_X) + 4 * 127, c127);
    words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value,
                               Packet(PM4_MEM_WRITE, 2), memory.GetPhysicalAddress(done), uint32_t(kicks.size() + 1)});
    kicks.push_back(words.size());
  }
  Require(words.size() * 4 <= 65536, "predicated fetch ring capacity");
  for (size_t i = 0; i < words.size(); ++i)
    rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(ring + uint32_t(i * 4)), words[i]);
  gpu.InitializeRingBuffer(memory.GetPhysicalAddress(ring), 13);
  auto* marker = memory.TranslateVirtual<volatile uint32_t*>(done);
  auto count_log = [&](const char* text) {
    rex::log::Flush();
    std::ifstream log(output / "runtime.log");
    unsigned n = 0;
    for (std::string line; std::getline(log, line);) {
      const bool matching_draw = std::string_view(text) != "failed in the driver" ||
          line.find("PM4_DRAW_INDX_2(") != std::string::npos;
      n += matching_draw && line.find(text) != std::string::npos;
    }
    return n;
  };
  const char* const kRejected = "Vertex fetch constant 90 (";
  const char* const kFailed = "failed in the driver";
  // runtime.log is appended to across runs into the same directory.
  const unsigned rejected_before = count_log(kRejected), failed_before = count_log(kFailed);
  for (size_t k = 0; k < kicks.size(); ++k) {
    gpu.WriteRegister(uint32_t(Register::CP_RB_WPTR), uint32_t(kicks[k]));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (*marker != k + 1 && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    Require(*marker == k + 1, "predicated fetch draw completion");
    const unsigned rejected = count_log(kRejected) - rejected_before, failed = count_log(kFailed) - failed_before;
    std::cout << (k ? "active" : "inactive") << " fetch: rejected=" << rejected << " failed=" << failed << '\n';
    if (!k) Require(!rejected && !failed, "draw rejected for a vertex fetch that p0 predicates out");
    else Require(rejected == 1 && failed == 1, "active fetch with an invalid descriptor was not rejected");
  }
}
}
int wmain(int argc, wchar_t** argv) {
  if (argc != 3 && argc != 4 && argc != 5) { std::cerr << "usage: x360n_native_probe native|xenos OUTPUT_DIRECTORY [--reject|--abi|--replay INPUT_DIRECTORY|--draw-replay|--draw-stress|--draw-timing|--draw-registry-locked|--draw-interleaved|--draw-system-resolve INPUT_DIRECTORY|--overlay|--overlay-system|--predicated-fetch|--pipeline-driver-cache]\n"; return 2; }
  try {
    Require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)), "COM setup");
    const std::filesystem::path output(argv[2]);
    auto plugin = std::filesystem::path(argv[1]).string();
    std::string backend = "d3d12";
    if (const auto colon = plugin.find(':'); colon != std::string::npos) {
      backend = plugin.substr(colon + 1); plugin.resize(colon);
    }
    std::filesystem::create_directories(output);
    std::vector<std::string> options{
        "--app.user_root="+rex::string::PathToUTF8(output/"user"),
        "--log.file_name="+rex::string::PathToUTF8(std::filesystem::absolute(output/"runtime.log"))};
    auto setting=[&](std::string_view name,std::string_view value) {
      options.emplace_back("--"+std::string(name)+"="+std::string(value));
    };
    const std::wstring_view replay_flag = argc == 5 ? std::wstring_view(argv[3]) : std::wstring_view();
    const bool stress = replay_flag == L"--draw-stress";
    const ReplayMode replay_mode = stress ? ReplayMode::kStress
        : replay_flag == L"--draw-timing" ? ReplayMode::kTiming
        : replay_flag == L"--draw-registry-locked" ? ReplayMode::kRegistryLocked
        : replay_flag == L"--draw-interleaved" ? ReplayMode::kInterleaved
        : replay_flag == L"--draw-system-resolve" ? ReplayMode::kSystemResolve : ReplayMode::kSingle;
    const bool draw_replay = replay_flag == L"--draw-replay" || replay_mode != ReplayMode::kSingle;
    if (draw_replay && plugin == "native")
      options.emplace_back("--app.cache_root=" + rex::string::PathToUTF8(output / "pipeline-cache"));
    RegistryGate registry_gate;
    if (plugin == "native" && draw_replay) setting("native_stats", "true");
    if (stress) setting("gpu.d3d12.debug", "true");
    if (draw_replay) {
      std::filesystem::create_directories(output / "shaders");
      setting("gpu.xenos.dump_shaders", (output / "shaders").string());
      setting("gpu.d3d12.dxbc_disasm", "true");
    }
    if (draw_replay && plugin == "xenos") {
      // ROV matches Native; X360N_PROBE_XENOS_RT_PATH=rtv measures host render targets.
      char rt_path[8]{};
      const DWORD rt_length = GetEnvironmentVariableA("X360N_PROBE_XENOS_RT_PATH", rt_path, sizeof(rt_path));
      setting("gpu.d3d12.render_target_path", rt_length && rt_length < sizeof(rt_path) ? rt_path : "rov");
      setting("gpu.d3d12.bindless", "true");
      setting("gpu.xenos.async_shader_compilation", "false");
      setting("gpu.d3d12.pipeline_creation_threads", "0");
    }
    const bool driver_cache = argc == 4 && std::wstring_view(argv[3]) == L"--pipeline-driver-cache";
    const bool predicated_fetch = driver_cache || (argc == 4 && std::wstring_view(argv[3]) == L"--predicated-fetch");
    if (predicated_fetch) {
      // An async placeholder pipeline would skip the draw before the check.
      setting("gpu.xenos.async_shader_compilation", "false");
      std::filesystem::create_directories(output / "shaders");
      setting("gpu.xenos.dump_shaders", (output / "shaders").string());
    }
    const auto selected=plugin=="native" ? "native-"+backend : backend;
    x360n::GPUProbeApp app(output,plugin=="native" ? "rexgpu-native" : "rexgpu-xenos-"+backend,selected);
    const auto initialized=app.Init(rex::CLIArgList::Parse(options));
    if(!initialized)throw std::runtime_error(initialized.error().GetDescription());
    Require(app.GetProbeDriver().GetName()==selected,"selected driver must not fall back");
    std::cout<<"API selected: "<<backend<<"; implementation: "<<app.GetProbeDriver().GetName()<<'\n';
    if(replay_mode==ReplayMode::kRegistryLocked)registry_gate.Register();
    if(argc==4 && std::wstring_view(argv[3])==L"--abi") {
      Require(plugin=="native","ABI rejection test requires Native");
      auto module=GetModuleHandleW(L"rexgpu-native.dll");Require(module!=nullptr,"Native module loaded");
      using Create=rex::IInterface*(*)(const char*,rex::u32);
      using Enumerate=rex::u32(*)(rex::InterfaceType*,rex::u32);
      const auto create=reinterpret_cast<Create>(GetProcAddress(module,"ReXCreateInterface"));
      const auto enumerate=reinterpret_cast<Enumerate>(GetProcAddress(module,"ReXEnumerateInterfaces"));
      Require(create && enumerate && GetProcAddress(module,"ReXBuildIdentity"),"official versioned module exports");
      Require(create(rex::IModule::kInterface.name,rex::IModule::kInterface.version+1)==nullptr,"reject wrong interface ABI");
      Require(create("unsupported-interface",1)==nullptr,"reject unknown interface");
      auto* provider=static_cast<rex::IDriverModule*>(create(rex::IDriverModule::kInterface.name,rex::IDriverModule::kInterface.version));
      Require(provider!=nullptr,"official graphics provider interface");
      Require(!static_cast<rex::IModule*>(create(rex::IModule::kInterface.name,rex::IModule::kInterface.version))->QueryInterface(rex::IDriverModule::kInterface.name,rex::IDriverModule::kInterface.version+1),"reject wrong provider ABI");
      Require(enumerate(nullptr,0)>=2,"module lists its interfaces without an output buffer");
      const auto drivers=provider->GetDrivers();
      Require(std::none_of(drivers.begin(),drivers.end(),[](const auto& driver){return driver.name=="invalid-api";}),"reject unsupported API without fallback");
#if X360N_PROBE_HAS_VULKAN
      Require(std::any_of(drivers.begin(),drivers.end(),[](const auto& driver){return driver.name=="native-vulkan";}),"enabled Vulkan driver is registered");
#else
      Require(std::none_of(drivers.begin(),drivers.end(),[](const auto& driver){return driver.name=="native-vulkan";}),"disabled Vulkan is unavailable");
#endif
      for(const auto* name:{L"rexgpu-xenos.dll",L"rexgpu-xenos-d3d12.dll",L"rexgpu-xenos-vulkan.dll"})
        Require(GetModuleHandleW(name)==nullptr,"Native must not load Xenos plugin");
      app.Shutdown();std::cout<<"PASS official module ABI, invalid interface/API rejection, configured Vulkan, no Xenos loaded\n";return 0;
    }
    auto& graphics = static_cast<rex::gpu::IGraphicsDriver&>(app.GetProbeDriver());
    auto* gpu = static_cast<rex::gpu::XenosGraphicsDriverBase*>(graphics.AsXenos());
    Require(gpu != nullptr, "GPU probe requires a Xenos-family driver");
    const auto surface = graphics.SetSurface({});
    if (!surface) throw std::runtime_error(surface.error().GetDescription());
    rex::kernel::TitleRuntime runtime(rex::ppc::PPCImage{});
    const auto game = runtime.GetTitlePaths().game_root.Set(output);
    const auto entry = runtime.GetTitlePaths().entry.Set(std::string{});
    Require(bool(game) && bool(entry), "GPU probe paths unavailable");
    const auto loaded = runtime.Load();
    if (!loaded) throw std::runtime_error(loaded.error().GetDescription());
    auto* memory = dynamic_cast<rex::kernel::GuestAddressSpace*>(&runtime.GetGuestHeap());
    Require(memory != nullptr, "GPU probe requires the canonical address space");
    const auto attached = graphics.AttachTitle(rex::TitleInfo{}, runtime.GetPhysicalMemory(),
        runtime.GetPhysicalWriteWatch(), runtime.GetGuestInterrupts());
    if (!attached) throw std::runtime_error(attached.error().GetDescription());
    rex::ScopeGuard detach([&] { graphics.DetachTitle(); });
    if (predicated_fetch) {
      Require(plugin == "xenos", "predicated fetch probe requires Xenos");
#if X360N_PROBE_HAS_VULKAN
      if (driver_cache) {
        Require(backend == "vulkan", "driver cache probe requires Vulkan");
        DriverCacheProbe::Install(*static_cast<rex::gpu::XenosGraphicsDriverBase*>(gpu));
      }
#else
      Require(!driver_cache, "driver cache probe requires Vulkan build");
#endif
      PredicatedFetchDraws(*gpu, *memory, output);
      detach.Reset(); runtime.Unload(rex::kernel::TitleUnloadReason::kAppStop); app.Shutdown();
#if X360N_PROBE_HAS_VULKAN
      if (driver_cache) {
        Require(DriverCacheProbe::calls.load() != 0, "no graphics pipelines observed");
        Require(DriverCacheProbe::uncached.load() == 0, "Xenos Vulkan guest pipelines bypass the driver cache");
        std::cout << "PASS driver pipeline cache used for " << DriverCacheProbe::calls.load() << " pipelines\n";
      }
#endif
      std::cout << "PASS predicated-out invalid vertex fetch\n"; return 0;
    }
    if (draw_replay) {
      std::optional<QueueTimestamps> queue_timestamps;
      if (replay_mode == ReplayMode::kTiming && backend == "d3d12")
        queue_timestamps.emplace(*static_cast<rex::gpu::d3d12::D3D12Provider*>(
            static_cast<rex::gpu::XenosGraphicsDriverBase*>(gpu)->GetProvider()));
      ReplayDraw(*gpu, *memory, argv[4], output, replay_mode, &registry_gate,
                 queue_timestamps ? &*queue_timestamps : nullptr);
      queue_timestamps.reset();  // Its D3D12 objects go before the provider's device.
      detach.Reset(); runtime.Unload(rex::kernel::TitleUnloadReason::kAppStop); app.Shutdown();
      std::cout << "PASS isolated draw capture\n"; return 0;
    }
    const bool replay = argc == 5 && std::wstring_view(argv[3]) == L"--replay";
    unsigned width = 256, height = 128, pitch = 320, replay_tiled = 0, replay_endian = 0, replay_swizzle = 0, replay_rgb10 = 0;
    std::vector<uint8_t> replay_pixels;
    uint32_t replay_lut[384]{};
    if (replay) {
      const std::filesystem::path input(argv[4]);
      std::ifstream metadata(input / "scanout.txt");
      metadata >> width >> height >> pitch >> replay_tiled >> replay_endian >> replay_swizzle >> replay_rgb10;
      Require(bool(metadata) && replay_rgb10 && width && height && pitch >= width, "replay metadata");
      std::ifstream pixels(input / "pixels.bin", std::ios::binary);
      replay_pixels.assign(std::istreambuf_iterator<char>(pixels), {});
      std::ifstream lut(input / "lut.bin", std::ios::binary);
      lut.read(reinterpret_cast<char*>(replay_lut), sizeof(replay_lut));
      Require(bool(lut), "replay gamma ramp");
    }
    const unsigned image_bytes = pitch * ((height + 31) & ~31u) * 4;
    const auto image = memory->SystemHeapAlloc(image_bytes, 4096, rex::kernel::kSystemHeapPhysical);
    const auto ring = memory->SystemHeapAlloc(8192, 4096, rex::kernel::kSystemHeapPhysical);
    const auto done = memory->SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
    Require(image && ring && done, "guest allocations");
    const auto physical_image = memory->GetPhysicalAddress(image);
    const auto physical_ring = memory->GetPhysicalAddress(ring);
    const auto physical_done = memory->GetPhysicalAddress(done);
    Require(physical_image != UINT32_MAX && physical_ring != UINT32_MAX && physical_done != UINT32_MAX, "physical allocation translation");
    // --overlay-system programs the plane through VdSwap's system command buffer
    // (PM4_XE_SYSTEM_COMMANDS), which also clobbers the title's scanout fetch.
    const bool overlay_system = argc == 4 && std::wstring_view(argv[3]) == L"--overlay-system";
    const bool overlay_test = overlay_system || (argc == 4 && std::wstring_view(argv[3]) == L"--overlay");
    const auto overlay_image = overlay_test ? memory->SystemHeapAlloc(64 * 64 * 4, 4096, rex::kernel::kSystemHeapPhysical) : 0;
    if (overlay_test) Require(overlay_image != 0, "overlay allocation");
    const auto system_list = overlay_system ? memory->SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical) : 0;
    const auto system_fence = overlay_system ? memory->SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical) : 0;
    if (overlay_system) Require(system_list && system_fence, "system command allocation");
    if (argc == 4 && !overlay_test) {
      std::vector<uint32_t> words;
      const std::wstring_view mode(argv[3]);
      if (mode == L"--reject") words = {Packet(0x7e, 1), 0};
      else if (mode == L"--reject-inline") words = {Packet(PM4_IM_LOAD_IMMEDIATE, 3), 0, 9, 0};
      else if (mode == L"--reject-draw") {
        reg::VGT_DRAW_INITIATOR draw{}; draw.prim_type = PrimitiveType::kTriangleList;
        draw.source_select = SourceSelect::kImmediate; draw.num_indices = 3;
        words = {Packet(PM4_DRAW_INDX_2, 1), draw.value};
      } else throw std::runtime_error("unknown probe mode");
      words.insert(words.end(), {Packet(PM4_MEM_WRITE, 2), physical_done, 1});
      for (unsigned i = 0; i < words.size(); ++i)
        rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual(ring + i * 4), words[i]);
      gpu->InitializeRingBuffer(physical_ring, 10);
      gpu->WriteRegister(uint32_t(Register::CP_RB_WPTR), unsigned(words.size()));
      auto* marker = memory->TranslateVirtual<volatile uint32_t*>(done);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (*marker != 1 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      Require(*marker == 1, "rejection probe timed out without explicit failure");
      std::cerr << "UNSUPPORTED PACKET WAS RETIRED\n";
      return 0;
    }
    uint16_t gamma[768];
    uint64_t tested = 0;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned frame = replay ? 24 : 0; frame < (replay ? 25u : 48u); ++frame) {
      if (overlay_test) width = (frame & 1) ? 192 : 256; // Resize every frame.
      const bool pwl = frame >= 24;
      TextureFetch fetch{};
      fetch.type = FetchConstantType::kTexture; fetch.dimension = DataDimension::k2DOrStacked;
      fetch.format = TextureFormat::k_8_8_8_8; fetch.pitch = pitch / 32;
      if (pwl) fetch.format = frame & 2 ? TextureFormat::k_2_10_10_10 : TextureFormat::k_2_10_10_10_AS_16_16_16_16;
      fetch.base_address = physical_image >> 12;
      fetch.size_2d.width = width - 1; fetch.size_2d.height = height - 1;
      fetch.swizzle = frame & 1 ? 0x60a : 0x688; // BGRA / RGBA
      fetch.tiled = (frame / 4) & 1;
      fetch.endianness = Endian(frame & 3);
      auto* data = memory->TranslateVirtual<uint8_t*>(image);
      std::memset(data, 0, image_bytes);
      for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
        uint32_t color = x | ((y * 2) << 8) | (((x ^ y ^ frame) & 255) << 16) | 0xff000000;
        if (pwl) color = (x * 4 + (y & 3)) | ((y * 8 + (x & 7)) << 10) |
            (((x ^ y ^ frame) * 4 + (y & 3)) << 20) | 0xc0000000;
        color = GPUSwap(color, fetch.endianness);
        const auto offset = fetch.tiled ? texture_util::GetTiledOffset2D(x, y, pitch, 2) : (y * pitch + x) * 4;
        std::memcpy(data + offset, &color, 4);
      }
      if (replay) {
        Require(replay_pixels.size() == image_bytes, "replay extent");
        std::memcpy(data, replay_pixels.data(), image_bytes);
        fetch.tiled = replay_tiled; fetch.endianness = Endian(replay_endian); fetch.swizzle = replay_swizzle;
      }
      for (unsigned c = 0; c < 3; ++c) for (unsigned i = 0; i < 256; ++i)
        gamma[c * 256 + i] = uint16_t((i * 65535u / 255u) >> (frame >= 16 ? c : 0));
      // The same ABI system-frame path used by original dashboard transitions.
      if (!pwl) Require(gpu->PresentSystemFrame(reinterpret_cast<const uint32_t*>(&fetch), gamma), "system frame");
      // Then a real guest ring: TYPE0 fetch, XE_SWAP from VdSwap, MEM_WRITE completion.
      std::vector<uint32_t> words{(5u << 16) | uint32_t(Register::SHADER_CONSTANT_FETCH_00_0)};
      const auto* raw = reinterpret_cast<const uint32_t*>(&fetch);
      words.insert(words.end(), raw, raw + 6);
      if (overlay_test) {
        const uint32_t colors[]{0x00FFFFFF, 0xFFFF0000, 0xFF0000FF, 0x8000FF00};
        for (unsigned y = 0; y < 64; ++y) for (unsigned x = 0; x < 64; ++x) {
          const auto offset = texture_util::GetTiledOffset2D(x, y, 64, 2);
          std::memcpy(memory->TranslateVirtual<uint8_t*>(overlay_image) + offset, &colors[x / 16], 4);
        }
        std::vector<uint32_t> list;
        auto& target = overlay_system ? list : words;
        auto set = [&](unsigned index, uint32_t value) { target.insert(target.end(), {index, value}); };
        set(uint32_t(Register::D1OVL_ENABLE), frame % 4 != 3);
        set(uint32_t(Register::D1OVL_CONTROL1), 0);
        set(uint32_t(Register::D1OVL_SURFACE_ADDRESS), memory->GetPhysicalAddress(overlay_image));
        set(uint32_t(Register::D1OVL_PITCH), 64);
        // Probe uses display coordinates from VdQueryVideoMode (1280x720).
        set(uint32_t(Register::D1OVL_START), (32 << 16) | 16);
        set(uint32_t(Register::D1OVL_END), (96 << 16) | 80);
        set(uint32_t(Register::D1OVL_SURFACE_OFFSET_X), 32);
        set(uint32_t(Register::D1OVL_SURFACE_OFFSET_Y), 16);
        if (overlay_system) {
          // The title's state must be restored after the system buffer: a wrong
          // scanout fetch would fail the swap or the pixel comparison below.
          target.push_back((5u << 16) | uint32_t(Register::SHADER_CONSTANT_FETCH_00_0));
          target.insert(target.end(), 6, 0);
          for (unsigned i = 0; i < list.size(); ++i)
            rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual(system_list + i * 4), list[i]);
          words.insert(words.end(), {Packet(PM4_XE_SYSTEM_COMMANDS, 10), memory->GetPhysicalAddress(system_list),
              uint32_t(list.size()), memory->GetPhysicalAddress(system_fence), frame + 1});
          words.insert(words.end(), raw, raw + 6);
        }
      }
      if (pwl) {
        // Exercise actual guest PWL programming, with independent RGB slopes.
        words.insert(words.end(), {uint32_t(Register::DC_LUT_RW_MODE), 1,
            uint32_t(Register::DC_LUT_WRITE_EN_MASK), 7, uint32_t(Register::DC_LUT_RW_INDEX), 0});
        for (unsigned i = 0; i < 128; ++i) for (unsigned c = 0; c < 3; ++c) {
          const unsigned shift = frame >= 40 ? c : 0;
          const unsigned base = ((i * 512) >> shift) & ~63u;
          const unsigned delta = 512 >> shift;
          words.insert(words.end(), {uint32_t(Register::DC_LUT_PWL_DATA), replay ? replay_lut[i * 3 + c] : base | (delta << 16)});
        }
      }
      words.insert(words.end(), {Packet(PM4_WAIT_REG_MEM, 5), 7, 0, 0, 0, 0});
      words.insert(words.end(), {Packet(PM4_XE_SWAP, 4), kSwapSignature, physical_image,
          width, height, Packet(PM4_MEM_WRITE, 2), physical_done, frame + 1});
      for (unsigned i = 0; i < words.size(); ++i)
        rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual(ring + i * 4), words[i]);
      gpu->InitializeRingBuffer(physical_ring, 10);
      gpu->WriteRegister(uint32_t(Register::CP_RB_WPTR), uint32_t(words.size()));
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      auto* marker = memory->TranslateVirtual<volatile uint32_t*>(done);
      while (*marker != frame + 1 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      Require(*marker == frame + 1, "PM4 completion deadline");
      if (overlay_system)
        Require(rex::memory::load_and_swap<uint32_t>(memory->TranslateVirtual(system_fence)) == frame + 1,
                "system command buffer completion fence");
      rex::gpu::RawImage capture;
      Require(gpu->CaptureGuestOutput(capture), "GPU capture");
      Require(capture.width == width && capture.height == height, "capture size");
      unsigned max_error = 0;
      for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
        unsigned expected[] = {x, y * 2, (x ^ y ^ frame) & 255};
        if (pwl) {
          expected[0] = x * 4 + (y & 3);
          expected[1] = y * 8 + (x & 7);
          expected[2] = (x ^ y ^ frame) * 4 + (y & 3);
        }
        if (frame & 1) std::swap(expected[0], expected[2]);
        if (replay) {
          uint32_t packed;
          const auto offset = fetch.tiled ? texture_util::GetTiledOffset2D(x, y, pitch, 2) : (y * pitch + x) * 4;
          std::memcpy(&packed, replay_pixels.data() + offset, 4);
          packed = GPUSwap(packed, fetch.endianness);
          const unsigned channels[]{packed & 1023, (packed >> 10) & 1023, (packed >> 20) & 1023, (packed >> 30) * 341, 0, 1023};
          for (unsigned c = 0; c < 3; ++c) expected[c] = channels[(fetch.swizzle >> (c * 3)) & 7];
        }
        for (unsigned c = 0; c < 3; ++c) {
          if (overlay_test && frame % 4 != 3) {
            const double sx = (x + 0.5) * 1280.0 / width, sy = (y + 0.5) * 720.0 / height;
            if (sx >= 32 && sx < 96 && sy >= 16 && sy < 80) {
              const unsigned stripe = unsigned(sx - 32) / 16;
              const unsigned colors[4][3]{{255,255,255},{255,0,0},{0,0,255},{0,255,0}};
              const double alpha = stripe == 0 ? 0 : stripe == 3 ? 128.0/255.0 : 1;
              const unsigned limit = pwl ? 1023 : 255;
              expected[c] = unsigned(std::lround(expected[c] * (1-alpha) + colors[stripe][c] * (double(limit)/255.0) * alpha));
            }
          }
          // Hardware LUT is 10-bit, exposed to the guest as 16-bit entries.
          const unsigned value = pwl ? 0 : gamma[c * 256 + expected[c]] >> 6;
          int reference = int((value * 255 + 511) / 1023);
          if (pwl) {
            const unsigned shift = frame >= 40 ? c : 0;
            const unsigned base = (((expected[c] >> 3) * 512) >> shift) & ~63u;
            const double linear = base + double(512 >> shift) * (expected[c] & 7) / 8;
            reference = int(std::min(1.0, linear / 65472.0) * 255 + 0.5);
            if (replay) {
              const auto entry = replay_lut[(expected[c] >> 3) * 3 + c];
              const double value = (entry & 65535) + double(entry >> 16) * (expected[c] & 7) / 8;
              reference = int(std::clamp(value / 65472.0, 0.0, 1.0) * 255 + 0.5);
            }
          }
          const int actual = capture.data[y * capture.stride + x * 4 + c];
          max_error = std::max(max_error, unsigned(std::abs(reference - actual)));
          ++tested;
        }
      }
      if (replay || frame == 0 || frame == 7 || frame == 23 || frame == 31 || frame == 47) {
        WritePNG(output / ("frame-" + std::to_string(frame) + ".png"), capture);
      }
      std::cout << "frame=" << frame << " tiled=" << fetch.tiled << " endian=" << uint32_t(fetch.endianness)
                << " max_channel_error=" << max_error << '\n';
      Require(max_error <= 1, "GPU pixel comparison exceeds one 8-bit level");
    }
    detach.Reset();
    memory->SystemHeapFree(image); memory->SystemHeapFree(ring); memory->SystemHeapFree(done);
    if (overlay_image) memory->SystemHeapFree(overlay_image);
    if (system_list) { memory->SystemHeapFree(system_list); memory->SystemHeapFree(system_fence); }
    runtime.Unload(rex::kernel::TitleUnloadReason::kAppStop); app.Shutdown();
    std::cout << "PASS plugin=" << plugin << " frames=" << (replay ? 1 : 48) << " checked_channels=" << tested
              << " elapsed_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start).count()
              << " shutdown=clean (diagnostic, not an FPS benchmark)\n";
    return 0;
  } catch (const std::exception& e) { std::cerr << "FAIL: " << e.what() << '\n'; return 1; }
}
