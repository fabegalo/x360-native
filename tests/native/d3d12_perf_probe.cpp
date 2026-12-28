// Headless production D3D12Render workloads. Synthetic throughput is not FPS.
#include "../../src/native/d3d12/d3d12_render.h"
#include "../../src/native/d3d12/d3d12_scanout.h"
#include "../../src/native/d3d12/d3d12_hybrid.h"
#include "../../src/native/commands/primitive_indices.h"
#include "../../src/gpu_probe_app.h"
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/heap.h>
#include <rex/ppc/image.h>
#include <rex/string/text.h>
#include <gpu/xenos/xenos_graphics_driver_base.h>
#include <rex/chrono/frame_timing.h>
#include <rex/logging/log_category.h>
#include <rex/xenos/ucode.h>
#include <Windows.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <condition_variable>
#include <mutex>
#include <thread>
using namespace x360n::native;
using namespace rex::gpu;
using namespace rex::xenos;
namespace xenos=rex::xenos;
namespace ucode=rex::xenos::ucode;
namespace texture_util=rex::xenos;
extern "C" rex::IInterface* ReXCreateInterface(const char*,rex::u32);
namespace {
void Require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
std::vector<uint32_t> ExportShader() {
  using namespace ucode;
  const uint64_t alloc = (uint64_t(AllocType::kMemory) << 41) | (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  const uint64_t exec = 1 | (uint64_t(2) << 12) | (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  return {uint32_t(alloc), uint32_t(alloc >> 32) | uint32_t(exec << 16), uint32_t(exec >> 16),
      32 | (1u << 15) | (15u << 16), 0x6Cu << 16, (1u << 8) | (1u << 31) | (uint32_t(AluVectorOpcode::kMad) << 24),
      33 | (1u << 15) | (15u << 16), 0, (uint32_t(AluVectorOpcode::kMax) << 24) | (2u << 16) | (2u << 8)};
}
std::vector<uint32_t> TextureExportShader() {
  using namespace ucode;
  const uint64_t alloc = (uint64_t(AllocType::kMemory) << 41) | (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  const uint64_t exec = 1 | (uint64_t(3) << 12) | (uint64_t(1) << 18) |
      (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  return {uint32_t(alloc), uint32_t(alloc >> 32) | uint32_t(exec << 16), uint32_t(exec >> 16),
      // eA = c0 + vertex_index * c1, preserving r0 for the fetch coordinates.
      32 | (1u << 15) | (15u << 16), 0x6Cu << 16,
      (1u << 8) | (1u << 31) | (uint32_t(AluVectorOpcode::kMad) << 24),
      // tfetch2D r1.xyzw, r0.xyz, tf0, explicit LOD 0, fetch-constant filters.
      uint32_t(FetchOpcode::kTextureFetch) | (1u << 12) | (0x24u << 26),
      0x688u | (3u << 12) | (3u << 14) | (3u << 16) | (7u << 18) | (3u << 24) | (3u << 26),
      uint32_t(FetchOpDimension::k2D) << 14,
      // eM0 = r1.
      33 | (1u << 15) | (15u << 16), 0,
      (uint32_t(AluVectorOpcode::kMax) << 24) | (1u << 16) | (1u << 8) | (3u << 30)};
}
std::vector<uint32_t> RasterShader(bool vertex, unsigned constant = 0) {
  using namespace ucode;
  const uint64_t alloc = (uint64_t(vertex ? AllocType::kVsPosition : AllocType::kPsColors) << 41) |
      (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  const uint64_t exec = 1 | (uint64_t(vertex ? 2 : 1) << 12) | (uint64_t(vertex) << 16) |
      (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  std::vector<uint32_t> code{uint32_t(alloc), uint32_t(alloc >> 32) | uint32_t(exec << 16), uint32_t(exec >> 16)};
  if (vertex) code.insert(code.end(), {(1u << 12) | (1u << 19),
      0x688u | (1u << 13) | (uint32_t(VertexFormat::k_32_32_32_32_FLOAT) << 16), 4});
  code.insert(code.end(), {(vertex ? 62u : 0u) | (1u << 15) | (15u << 16), 0,
      (uint32_t(AluVectorOpcode::kMax) << 24) |
          (vertex ? (1u << 16) | (1u << 8) | (3u << 30) : (constant << 16) | (constant << 8))});
  return code;
}
uint64_t CpuNs() {
  FILETIME c, e, k, u;
  Require(GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u), "process CPU clock");
  auto ticks=[](FILETIME t) { return (uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime; };
  return (ticks(k)+ticks(u))*100;
}
void CheckPipelineInitialization(rex::gpu::d3d12::D3D12Provider& provider,
    rex::kernel::TitleRuntime& runtime, const XenosSettings& settings, RegisterFile& draw, RegisterFile& resolve,
    const std::filesystem::path& output) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  for (unsigned prelude=0;prelude<3;++prelude) {
    const auto directory=output/("cache-init-"+std::to_string(prelude));
    std::filesystem::path file;
    std::filesystem::file_time_type published{};
    for (unsigned run=0;run<2;++run) {
      D3D12Scanout backend(provider,settings,watch);
      backend.InitializeShaderStorage(directory,0);
      if (prelude==0) backend.SetSampleCounts({},false);
      else if (prelude==1) backend.ReadSampleCounts(false);
      else backend.Resolve(resolve, physical_memory);
      auto words=ExportShader();for(auto& word:words)word=rex::byte_swap(word);
      auto* shader=backend.LoadShader(ShaderType::kVertex,words.data(),uint32_t(words.size()));
      const auto start=std::chrono::steady_clock::now();
      backend.Draw(draw, physical_memory,shader,nullptr,PrimitiveType::kTriangleList,1,nullptr);
      const auto elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
      backend.Drain();
      if (!run) {
        for (const auto& entry:std::filesystem::recursive_directory_iterator(directory))
          if(entry.path().extension()==".pso") {Require(file.empty(),"one cache PSO expected");file=entry.path();}
        Require(!file.empty(),"non-shader initialization lost the pipeline cache directory");
        published=std::filesystem::last_write_time(file);
      } else Require(std::filesystem::last_write_time(file)==published,"valid driver cache was unnecessarily rewritten");
      std::cout<<"PASS cache_init prelude="<<prelude<<" run="<<run<<" draw_ms="<<elapsed<<"\n";
    }
  }
}
DXGI_QUERY_VIDEO_MEMORY_INFO VideoMemory(const rex::gpu::d3d12::D3D12Provider& provider) {
  Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
  Require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "memory budget factory");
  Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
  Require(SUCCEEDED(factory->EnumAdapterByLuid(provider.GetDevice()->GetAdapterLuid(), IID_PPV_ARGS(&adapter))), "memory budget adapter");
  DXGI_QUERY_VIDEO_MEMORY_INFO result;
  Require(SUCCEEDED(adapter->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&result)), "local video memory usage");
  return result;
}
// Keep workload and guest register setup identical to the Vulkan probe.
struct Render : D3D12Render {
  using D3D12Render::D3D12Render;
  void Flush(bool wait) { D3D12Render::Flush(wait ? kFlushDrain : kFlushCapacity); }
  void SyncGuestRead(uint32_t address, uint32_t length, uint32_t opcode) { SyncPacketRead(address,length,opcode); }
  Shader* LoadShader(ShaderType type, const uint32_t* words, uint32_t count) { return shaders.Load(type,words,count); }
};
void CheckTextureViews(Render& render, RegisterFile draw, rex::kernel::TitleRuntime& runtime, const XenosSettings& settings, uint32_t output) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  const auto source = memory.SystemHeapAlloc(65536, 4096, rex::kernel::kSystemHeapPhysical);
  Require(source != 0, "texture descriptor source allocation");
  auto words = TextureExportShader();
  for (auto& word : words) word = rex::byte_swap(word);
  auto* vs = render.LoadShader(ShaderType::kVertex, words.data(), uint32_t(words.size()));
  TextureFetch fetch{};
  fetch.type = FetchConstantType::kTexture; fetch.dimension = DataDimension::k2DOrStacked;
  fetch.format = TextureFormat::k_32_32_32_32_FLOAT; fetch.pitch = 1;
  fetch.base_address = memory.GetPhysicalAddress(source) >> 12;
  fetch.size_2d.width = fetch.size_2d.height = 31;
  fetch.swizzle = 0x688;
  fetch.clamp_x = fetch.clamp_y = fetch.clamp_z = ClampMode::kClampToEdge;
  auto set_fetch = [&] { std::memcpy(&draw[uint32_t(Register::SHADER_CONSTANT_FETCH_00_0)], &fetch, sizeof(fetch)); };
  set_fetch();
  const uint32_t physical = memory.GetPhysicalAddress(output);
  auto issue = [&](unsigned slot) {
    draw[uint32_t(Register::SHADER_CONSTANT_000_X)] = ((physical + slot * 16) >> 2) | (1u << 30);
    render.Draw(draw, physical_memory, vs, nullptr, PrimitiveType::kTriangleList, 1, nullptr);
  };
  auto verify = [&](unsigned slot, const std::array<float, 4>& value) {
    Require(!std::memcmp(memory.TranslatePhysical(physical + slot * 16), value.data(), sizeof(value)),
        "texture descriptor sampled unexpected resource/swizzle bytes");
  };
  const std::array<float, 4> first{.25f, .5f, .75f, 1.f}, second{1.f, .75f, .5f, .25f};
  auto fill = [&](const std::array<float, 4>& value) {
    for (unsigned i = 0; i < 1024; ++i)
      std::memcpy(memory.TranslateVirtual<uint8_t*>(source) + i * 16, value.data(), sizeof(value));
  };
  fill(first);
  issue(0); render.Flush(true); verify(0, first); // Warm the real driver pipeline.
  issue(0);
  const auto before = render.performance();
  const auto start = std::chrono::steady_clock::now();
  const auto cpu = CpuNs();
  for (unsigned i = 0; i < 6000; ++i) issue(0);
  const auto after = render.performance();
  render.Flush(true);
  std::cout << "TEXTURE_BINDING_WORKLOAD draws=6000 wall_ms="
      << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
      << " cpu_ms=" << double(CpuNs() - cpu) / 1e6
      << " capacity_submissions=" << after.submissions - before.submissions
      << " new_views=" << after.texture_views - before.texture_views
      << " reused_views=" << after.texture_view_reuses - before.texture_view_reuses << '\n';
  Require(after.submissions == before.submissions, "resident texture bindings forced a capacity submission");
  Require(after.texture_views == before.texture_views && after.texture_view_reuses > before.texture_view_reuses,
      "resident texture bindings recreated immutable descriptors");
  // Keep both swizzles live in the same list: updating the first descriptor
  // in place would make both writes observe the second view on the GPU.
  issue(0);
  fetch.swizzle = 3 | (2 << 3) | (1 << 6) | (0 << 9); set_fetch();
  issue(1);
  render.Flush(true); verify(0, first); verify(1, second);
  fetch.swizzle = 0x688; set_fetch();
  // Watched CPU writes, repeated arena reuse and the unchanged resource view
  // must all retain fresh data, including when descriptor indices repeat.
  for (unsigned iteration = 0; iteration < 4; ++iteration) {
    const auto& value = iteration & 1 ? first : second;
    fill(value); issue(2); render.Flush(true); verify(2, value);
  }
  fetch.type = FetchConstantType::kInvalidTexture; set_fetch();
  issue(3); render.Flush(true); verify(3, {});
  memory.SystemHeapFree(source);
  std::cout << "PASS immutable texture descriptors: 6000 reuses, live swizzles, CPU writes, null view and arena lifetime\n";
}
void CheckConstantUploads(Render& render, RegisterFile draw, rex::kernel::TitleRuntime& runtime, const XenosSettings& settings, uint32_t output) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  const uint32_t physical = memory.GetPhysicalAddress(output) + 65536;
  auto load = [&](bool alternate) {
    auto code = ExportShader();
    if (alternate) code.back() = (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (3u << 16) | (3u << 8);
    for (auto& word : code) word = rex::byte_swap(word);
    return render.LoadShader(ShaderType::kVertex, code.data(), uint32_t(code.size()));
  };
  auto* vs = load(false); auto* other_vs = load(true);
  const std::array<float, 4> a{.25f, .5f, .75f, 1}, b{1, .75f, .5f, .25f};
  auto issue = [&](unsigned slot, const std::array<float, 4>& value, unsigned bank = 0, bool alternate = false) {
    draw[uint32_t(Register::SQ_VS_CONST)] = 0x000FF000 | bank;
    MemExportStream stream{};
    stream.base_address = (physical + slot * 16) >> 2; stream.const_0x1 = 1;
    stream.const_0x4b000000 = 0x4B000000; stream.format = ColorFormat::k_32_32_32_32_FLOAT;
    stream.num_format = SurfaceNumberFormat::kFloat; stream.const_0x4b0 = 0x4B0;
    stream.index_count = 1; stream.const_0x96 = 0x96;
    const auto base = uint32_t(Register::SHADER_CONSTANT_000_X) + bank * 4;
    std::memcpy(&draw[base], &stream, sizeof(stream));
    std::memset(&draw[base + 4], 0, 16); draw[base + 5] = std::bit_cast<uint32_t>(1.f);
    std::memcpy(&draw[base + (alternate ? 12 : 8)], value.data(), sizeof(value));
    render.Draw(draw, physical_memory, alternate ? other_vs : vs, nullptr, PrimitiveType::kTriangleList, 1, nullptr);
  };
  auto verify = [&](unsigned slot, const std::array<float, 4>& value) {
    Require(!std::memcmp(memory.TranslatePhysical(physical + slot * 16), value.data(), sizeof(value)),
        "cached draw constants changed exported bytes");
  };
  issue(0, a);
  const auto before = render.performance();
  for (unsigned i = 0; i < 64; ++i) issue(0, a);
  const auto after = render.performance();
  for (unsigned root : {0u, 1u, 3u, 4u}) {
    Require(after.constant_uploads[root] == before.constant_uploads[root] &&
        after.constant_reuses[root] - before.constant_reuses[root] == 64,
        "identical draw constants allocated another upload");
  }
  // Even unconsumed fields are compared, never trusted to a guest dirty bit.
  for (const auto change : {std::pair{uint32_t(Register::PA_CL_VTE_CNTL), 0u},
                            std::pair{uint32_t(Register::SHADER_CONSTANT_BOOL_000_031), 3u},
                            std::pair{uint32_t(Register::SHADER_CONSTANT_FETCH_00_0), 4u}}) {
    const auto prior = render.performance();
    draw[change.first] ^= change.second == 0 ? 1u << 8 : 1u;
    issue(0, a);
    Require(render.performance().constant_uploads[change.second] == prior.constant_uploads[change.second] + 1,
        "changed system/bool/fetch constants reused stale upload");
  }
  // All four different packed buffers remain referenced by queued draws.
  issue(1, a); issue(2, b); issue(3, b, 8); issue(4, a, 0, true);
  render.Flush(true);
  verify(0, a); verify(1, a); verify(2, b); verify(3, b); verify(4, a);
  for (unsigned i = 0; i < 4; ++i) {
    const auto prior = render.performance();
    issue(5, i & 1 ? a : b);
    for (unsigned root : {0u, 1u, 3u, 4u})
      Require(render.performance().constant_uploads[root] == prior.constant_uploads[root] + 1,
          "draw constant address survived recording arena rotation");
    render.Flush(true); verify(5, i & 1 ? a : b);
  }
  std::cout << "PASS draw constants: exact reuse, changed system/bool/fetch bytes, VS maps/banks, immutable exports and arenas\n";
}
void CheckResidentIndices(Render& render, RegisterFile draw, RegisterFile resolve,
    rex::kernel::TitleRuntime& runtime, const XenosSettings& settings, uint32_t output, bool check_constants = false) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  const auto vertices = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  const auto index_storage = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  Require(vertices && index_storage, "resident index allocations");
  auto load = [&](bool vertex, std::vector<uint32_t> words) {
    for (auto& word : words) word = rex::byte_swap(word);
    return render.LoadShader(vertex ? ShaderType::kVertex : ShaderType::kPixel, words.data(), uint32_t(words.size()));
  };
  auto* vs = load(true, RasterShader(true));
  auto* ps = load(false, RasterShader(false));
  const float triangle[]{-1, -1, .5f, 1, -1, 3, .5f, 1, 3, -1, .5f, 1};
  VertexFetch fetch{};
  fetch.type = FetchConstantType::kVertex; fetch.address = memory.GetPhysicalAddress(vertices) >> 2; fetch.size = 16;
  draw[uint32_t(Register::SHADER_CONSTANT_FETCH_00_0)] = fetch.dword_0;
  draw[uint32_t(Register::SHADER_CONSTANT_FETCH_00_1)] = fetch.dword_1;
  draw[uint32_t(Register::RB_MODECONTROL)] = uint32_t(EDRAMMode::kColorDepth);
  draw[uint32_t(Register::RB_SURFACE_INFO)] = 80;
  draw[uint32_t(Register::RB_COLOR_MASK)] = 15;
  draw[uint32_t(Register::RB_COLOR_INFO)] = 0; // RGBA8 at EDRAM base 0.
  reg::RB_BLENDCONTROL blend{};
  blend.color_srcblend = blend.alpha_srcblend = BlendFactor::kOne;
  draw[uint32_t(Register::RB_BLENDCONTROL0)] = blend.value;
  draw[uint32_t(Register::PA_CL_VTE_CNTL)] = 0x3F;
  auto fp = [&](unsigned reg, float value) { draw[reg] = std::bit_cast<uint32_t>(value); };
  fp(uint32_t(Register::PA_CL_VPORT_XSCALE), 16); fp(uint32_t(Register::PA_CL_VPORT_XOFFSET), 16);
  fp(uint32_t(Register::PA_CL_VPORT_YSCALE), -16); fp(uint32_t(Register::PA_CL_VPORT_YOFFSET), 16);
  fp(uint32_t(Register::PA_CL_VPORT_ZSCALE), 1); fp(uint32_t(Register::PA_CL_VPORT_ZOFFSET), 0);
  draw[uint32_t(Register::PA_SC_SCREEN_SCISSOR_BR)] = 32 | (32 << 16);
  draw[uint32_t(Register::PA_SC_WINDOW_SCISSOR_TL)] = 0x80000000;
  draw[uint32_t(Register::PA_SC_WINDOW_SCISSOR_BR)] = 32 | (32 << 16);
  draw[uint32_t(Register::PA_SU_VTX_CNTL)] = 1;
  const std::array<float, 4> color{.25f, .5f, .75f, 1};
  std::memcpy(&draw[uint32_t(Register::SHADER_CONSTANT_000_X) + 256 * 4], color.data(), sizeof(color));
  reg::RB_COPY_CONTROL copy{}; copy.copy_command = CopyCommand(1); copy.color_clear_enable = 1;
  resolve[uint32_t(Register::RB_COPY_CONTROL)] = copy.value;
  resolve[uint32_t(Register::RB_COLOR_CLEAR)] = resolve[uint32_t(Register::RB_COLOR_CLEAR_LO)] = 0;
  resolve[uint32_t(Register::RB_COPY_DEST_BASE)] = memory.GetPhysicalAddress(output) + 4096;
  auto capture = [&] {
    render.Resolve(resolve, physical_memory); render.Flush(true);
    const auto* bytes = memory.TranslatePhysical<const uint8_t*>(resolve[uint32_t(Register::RB_COPY_DEST_BASE)]);
    return std::vector<uint8_t>(bytes, bytes + 4096);
  };
  capture(); // Clear EDRAM before the first comparison.
  if (check_constants) {
    std::memcpy(memory.TranslateVirtual(vertices), triangle, sizeof(triangle));
    reg::VGT_DRAW_INITIATOR initiator{}; initiator.prim_type = PrimitiveType::kTriangleList;
    draw[uint32_t(Register::VGT_DRAW_INITIATOR)] = initiator.value;
    auto issue = [&](Shader* pixel) { render.Draw(draw, physical_memory, vs, pixel, PrimitiveType::kTriangleList, 3, nullptr); };
    issue(ps);
    const auto prior = render.performance(); issue(ps);
    Require(render.performance().constant_uploads[2] == prior.constant_uploads[2] &&
        render.performance().constant_reuses[2] == prior.constant_reuses[2] + 1,
        "identical pixel constants allocated another upload");
    const auto first = capture();
    Require(std::any_of(first.begin(), first.end(), [](uint8_t b) { return b != 0; }),
        "constant test reference triangle did not render");
    auto* other_ps = load(false, RasterShader(false, 1));
    const std::array<float, 4> other_color{1, .75f, .5f, .25f};
    std::memcpy(&draw[uint32_t(Register::SHADER_CONSTANT_000_X) + 257 * 4], other_color.data(), sizeof(other_color));
    issue(other_ps); const auto second = capture();
    Require(first != second, "pixel shader constant maps did not change color");
    // Keep both pixel uploads alive across compute resolve roots, in one list.
    issue(ps); render.Resolve(resolve, physical_memory);
    issue(other_ps); resolve[uint32_t(Register::RB_COPY_DEST_BASE)] += 4096; render.Resolve(resolve, physical_memory);
    render.Flush(true);
    Require(!std::memcmp(memory.TranslatePhysical(resolve[uint32_t(Register::RB_COPY_DEST_BASE)] - 4096), first.data(), first.size()) &&
        !std::memcmp(memory.TranslatePhysical(resolve[uint32_t(Register::RB_COPY_DEST_BASE)]), second.data(), second.size()),
        "queued draws overwrote earlier immutable pixel constants");
    resolve[uint32_t(Register::RB_COPY_DEST_BASE)] -= 4096;
    draw[uint32_t(Register::SQ_PS_CONST)] = 0x000FF080;
    std::memcpy(&draw[uint32_t(Register::SHADER_CONSTANT_000_X) + 128 * 4], other_color.data(), sizeof(other_color));
    issue(ps); Require(capture() == second, "pixel constant bank reused stale packed bytes");
    draw[uint32_t(Register::SQ_PS_CONST)] = 0x000FF100;
    std::cout << "PASS pixel constants: exact reuse, shader maps/banks and immutable pixels across compute roots\n";
  }
  const uint32_t indices_physical = memory.GetPhysicalAddress(index_storage);
  auto encode = [&](std::span<const uint32_t> indices, IndexFormat format, Endian endian, bool unaligned) {
    const unsigned bytes = format == IndexFormat::kInt16 ? 2 : 4;
    const unsigned size = (unsigned(indices.size()) * bytes + 3) & ~3u;
    std::vector<uint8_t> encoded(size);
    for (unsigned i = 0; i < indices.size(); ++i) for (unsigned b = 0; b < bytes; ++b) {
      const unsigned offset = (i * bytes + b) ^ (endian == Endian::k8in16 ? 1u : endian == Endian::k8in32 ? 3u : endian == Endian::k16in32 ? 2u : 0u);
      encoded.at(offset) = uint8_t(indices[i] >> (b * 8));
    }
    // R16 also exercises a valid address that is not aligned to four bytes.
    const unsigned offset = unaligned ? 65 : bytes == 2 ? 2 : 0;
    std::memcpy(memory.TranslateVirtual<uint8_t*>(index_storage) + offset, encoded.data(), encoded.size());
    return DrawIndices{format, endian, uint32_t(indices.size()), indices_physical + offset, size};
  };
  unsigned comparisons = 0;
  auto compare = [&](std::span<const uint32_t> indices, IndexFormat format, Endian endian,
                     PrimitiveType primitive, bool restart, int32_t offset, uint32_t minimum, uint32_t maximum,
                     uint32_t reset = 0xFFFFFF) {
    std::memset(memory.TranslateVirtual(vertices), 0, 4096);
    std::memcpy(memory.TranslateVirtual<uint8_t*>(vertices) + minimum * 16, triangle, sizeof(triangle));
    draw[uint32_t(Register::VGT_INDX_OFFSET)] = uint32_t(offset);
    draw[uint32_t(Register::VGT_MIN_VTX_INDX)] = minimum; draw[uint32_t(Register::VGT_MAX_VTX_INDX)] = maximum;
    reg::VGT_DRAW_INITIATOR initiator{}; initiator.prim_type = primitive;
    draw[uint32_t(Register::VGT_DRAW_INITIATOR)] = initiator.value;
    reg::PA_SU_SC_MODE_CNTL mode{}; mode.multi_prim_ib_ena = restart;
    draw[uint32_t(Register::PA_SU_SC_MODE_CNTL)] = mode.value;
    draw[uint32_t(Register::VGT_MULTI_PRIM_IB_RESET_INDX)] = reset;
    // An unaligned copy intentionally selects the existing CPU-normalized
    // path. It is the byte-for-byte reference for the identical guest indices.
    auto cpu = encode(indices, format, endian, true);
    render.Draw(draw, physical_memory, vs, ps, primitive, uint32_t(indices.size()), &cpu);
    const auto expected = capture();
    Require(std::any_of(expected.begin(), expected.end(), [](uint8_t b) { return b != 0; }),
        "reference indexed triangle did not render");
    auto gpu = encode(indices, format, endian, false);
    const auto before = render.performance();
    render.Draw(draw, physical_memory, vs, ps, primitive, uint32_t(indices.size()), &gpu);
    const auto after = render.performance();
    const auto actual = capture();
    Require(actual == expected, "resident and normalized index pixels differ");
    const bool strip_restart = restart && (primitive == PrimitiveType::kTriangleStrip || primitive == PrimitiveType::k2DTriStrip);
    const bool direct = (!strip_restart || (format == IndexFormat::kInt16 && reset == 0xFFFF)) && !NeedsPrimitiveConversion(primitive) &&
        (format == IndexFormat::kInt32 || endian == Endian::kNone || endian == Endian::k8in16);
    Require(after.gpu_index_draws - before.gpu_index_draws == unsigned(direct),
        "resident index path/fallback selection changed");
    Require(after.normalized_indices - before.normalized_indices == (direct ? 0 : indices.size()),
        "resident indices were normalized on the CPU");
    ++comparisons;
  };
  for (const auto format : {IndexFormat::kInt16, IndexFormat::kInt32})
    for (const auto endian : {Endian::kNone, Endian::k8in16, Endian::k8in32, Endian::k16in32}) {
      const std::array<uint32_t, 3> ordinary{0, 1, 2};
      compare(ordinary, format, endian, PrimitiveType::kTriangleList, false, 0, 0, 0xFFFFFF);
      // Test R16 values above INT16_MAX after zero-extension, and all 32-bit
      // bytes before the translator masks the guest vertex index to 24 bits.
      const std::array<uint32_t, 3> high = format == IndexFormat::kInt16
          ? std::array<uint32_t, 3>{65533, 65534, 65535}
          : std::array<uint32_t, 3>{0xAB000000, 0xAB000001, 0xAB000002};
      compare(high, format, endian, PrimitiveType::kTriangleList, false,
          format == IndexFormat::kInt16 ? -65533 : 0, 0, 0xFFFFFF);
    }
  const std::array<uint32_t, 3> clamped{0, 2, 999};
  compare(clamped, IndexFormat::kInt32, Endian::k8in32, PrimitiveType::kTriangleList, false, 0, 1, 3);
  const std::array<uint32_t, 3> strip{0, 1, 2};
  compare(strip, IndexFormat::kInt16, Endian::k8in16, PrimitiveType::kTriangleStrip, false, 0, 0, 0xFFFFFF);
  compare(strip, IndexFormat::kInt32, Endian::k8in32, PrimitiveType::kTriangleFan, false, 0, 0, 0xFFFFFF);
  const std::array<uint32_t, 7> restarted{0, 1, 2, 0xFFFFFF, 0, 1, 2};
  compare(restarted, IndexFormat::kInt32, Endian::k8in32, PrimitiveType::kTriangleStrip, true, 0, 0, 0xFFFFFF);
  const std::array<uint32_t, 10> restarted16{0xFFFF, 0, 1, 2, 0xFFFF, 0xFFFF, 0, 1, 2, 0xFFFF};
  for (auto endian : {Endian::kNone, Endian::k8in16, Endian::k8in32, Endian::k16in32}) {
    compare(restarted16, IndexFormat::kInt16, endian, PrimitiveType::kTriangleStrip, true, 0, 0, 0xFFFFFF, 0xFFFF);
    const std::array<uint32_t, 3> high16{65533, 65534, 65535};
    compare(high16, IndexFormat::kInt16, endian, PrimitiveType::kTriangleStrip, false, -65533, 0, 0xFFFFFF, 0xFFFF);
    compare(high16, IndexFormat::kInt16, endian, PrimitiveType::kTriangleList, true, -65533, 0, 0xFFFFFF, 0xFFFF);
  }
  const std::array<uint32_t, 7> custom_reset{0, 1, 2, 7, 0, 1, 2};
  compare(custom_reset, IndexFormat::kInt16, Endian::k8in16, PrimitiveType::kTriangleStrip, true, 0, 0, 0xFFFFFF, 7);

  // A GPU producer updates the index bytes in the resident mirror. The draw
  // must consume them without waiting for their guest readback publication.
  draw[uint32_t(Register::VGT_INDX_OFFSET)] = draw[uint32_t(Register::VGT_MIN_VTX_INDX)] = 0;
  draw[uint32_t(Register::VGT_MAX_VTX_INDX)] = 0xFFFFFF; draw[uint32_t(Register::PA_SU_SC_MODE_CNTL)] = 0;
  reg::VGT_DRAW_INITIATOR initiator{}; initiator.prim_type = PrimitiveType::kTriangleList;
  draw[uint32_t(Register::VGT_DRAW_INITIATOR)] = initiator.value;
  std::memcpy(memory.TranslateVirtual(vertices), triangle, sizeof(triangle));
  std::memset(memory.TranslateVirtual(index_storage), 0xCC, 16);
  RegisterFile producer;
  producer[uint32_t(Register::SQ_PROGRAM_CNTL)] = draw[uint32_t(Register::SQ_PROGRAM_CNTL)];
  producer[uint32_t(Register::SQ_VS_CONST)] = 0x000FF000;
  producer[uint32_t(Register::VGT_MAX_VTX_INDX)] = 0xFFFFFF;
  producer[uint32_t(Register::RB_MODECONTROL)] = uint32_t(EDRAMMode::kNoOperation);
  MemExportStream stream{}; stream.base_address = indices_physical >> 2; stream.const_0x1 = 1;
  stream.const_0x4b000000 = 0x4B000000; stream.format = ColorFormat::k_16_16_16_16;
  stream.num_format = SurfaceNumberFormat::kUnsignedInteger; stream.const_0x4b0 = 0x4B0;
  stream.index_count = 1; stream.const_0x96 = 0x96;
  std::memcpy(&producer[uint32_t(Register::SHADER_CONSTANT_000_X)], &stream, sizeof(stream));
  producer[uint32_t(Register::SHADER_CONSTANT_000_X) + 5] = std::bit_cast<uint32_t>(1.f);
  const std::array<float, 4> produced{0, 1, 2, 0};
  std::memcpy(&producer[uint32_t(Register::SHADER_CONSTANT_000_X) + 8], produced.data(), sizeof(produced));
  auto* exporter = load(true, ExportShader());
  render.Draw(producer, physical_memory, exporter, nullptr, PrimitiveType::kTriangleList, 1, nullptr);
  const auto before = render.performance();
  DrawIndices produced_indices{IndexFormat::kInt16, Endian::kNone, 3, indices_physical, 8};
  render.Draw(draw, physical_memory, vs, ps, PrimitiveType::kTriangleList, 3, &produced_indices);
  Require(render.performance().submissions == before.submissions, "GPU index consumer waited for CPU readback");
  const auto produced_pixels = capture();
  const std::array<uint16_t, 4> expected_indices{0, 1, 2, 0};
  Require(!std::memcmp(memory.TranslatePhysical(indices_physical), expected_indices.data(), 8), "GPU index producer bytes");
  const auto cpu = encode(strip, IndexFormat::kInt16, Endian::kNone, true);
  render.Draw(draw, physical_memory, vs, ps, PrimitiveType::kTriangleList, 3, &cpu);
  Require(capture() == produced_pixels, "GPU-produced resident indices differ from CPU-normalized pixels");
  for (const auto invalid : {DrawIndices{IndexFormat::kInt16, Endian::kNone, 3, indices_physical, 5},
                            DrawIndices{IndexFormat::kInt32, Endian::kNone, 3, 0x1FFFFFF8, 12},
                            DrawIndices{IndexFormat::kInt32, Endian::kNone, 2, indices_physical, 12}}) {
    bool rejected = false;
    try { render.Draw(draw, physical_memory, vs, ps, PrimitiveType::kTriangleList, 3, &invalid); }
    catch (const std::runtime_error&) { rejected = true; }
    Require(rejected, "resident indices bypassed extent validation");
  }
  render.Flush(true);
  memory.SystemHeapFree(index_storage); memory.SystemHeapFree(vertices);
  std::cout << "PASS resident indices: " << comparisons
      << " normalized/GPU pixel pairs, endian, offset/clamp, restart/conversion fallbacks, CPU writes, GPU producer, arenas and bounds\n";
}
void CheckResolveContracts(Render& render, RegisterFile& regs,
    rex::kernel::TitleRuntime& runtime, const XenosSettings& settings, uint32_t output) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  const uint32_t physical=memory.GetPhysicalAddress(output)+65536;
  reg::RB_COPY_CONTROL control{}; control.copy_command=CopyCommand(1); control.color_clear_enable=1;
  regs[uint32_t(Register::RB_COPY_CONTROL)]=control.value;
  auto resolve=[&](unsigned index,uint32_t clear) {
    regs[uint32_t(Register::RB_COPY_DEST_BASE)]=physical+index*4096;
    regs[uint32_t(Register::RB_COLOR_CLEAR)]=clear;
    regs[uint32_t(Register::RB_COLOR_CLEAR_LO)]=clear;
    render.Resolve(regs, physical_memory); render.Flush(false);
  };
  constexpr uint32_t a=0x332211FF,b=0x11CC22FF;
  resolve(0,a); resolve(1,b); resolve(2,0);
  render.CompleteGuestWrites(kGuestSyncEvent,0);
  for(unsigned i=0;i<1024;++i) {
    Require(memory.TranslatePhysical<const uint32_t*>(physical+4096)[i]==a,"colored resolve A bytes");
    Require(memory.TranslatePhysical<const uint32_t*>(physical+8192)[i]==b,"colored resolve B bytes");
  }
  ScanoutTexture input{physical+4096,32,32,32,1,0,0|(1<<3)|(2<<6)|(3<<9),4096,false},scaled;
  // Scaled front buffers stay GPU resident (gathered for the scanout).
  const bool enhanced=render.PrepareScanout(input,scaled)!=0;
  if(GetNativeQualitySettings().scale_x>1) {
    Require(enhanced&&scaled.width==input.width*GetNativeQualitySettings().scale_x,"scaled resolve pages not current");
    *memory.TranslateVirtual<uint32_t*>(output+65536+4096)=0x89ABCDEF;
    Require(!render.PrepareScanout(input,scaled),"CPU write kept stale scaled pages");
  }
  std::cout<<"PASS colored resolves and scaled pages\n";
}
void CheckHybridTransfers(Render& render) {
  render.Flush(true);
  auto original = render.ReadEdram();
  for (uint32_t i = 0; i < xenos::kEDRAMSizeBytes / 4; ++i) {
    const uint32_t word = i * 1664525u + 1013904223u;
    std::memcpy(original.bytes.data() + i * 4, &word, 4);
  }
  render.WriteEdram(original);
  D3D12HybridColor hybrid(render);
  unsigned comparisons = 0;
  for (unsigned msaa = 0; msaa < 3; ++msaa) for (unsigned base : {0u, xenos::kEDRAMTileCount-4}) {
    HybridColorKey key{base, (160u << (msaa == 2)) / 80, 160, 32, msaa, 3, 5, 157, 29};
    hybrid.Begin(key);
    hybrid.End();
    const auto actual = render.ReadEdram();
    Require(actual.bytes == original.bytes, "hybrid color import/export changed EDRAM or counter bytes");
    Require(actual.sample_counting == original.sample_counting, "hybrid color changed sample counting state");
    ++comparisons;
  }
  // Tall tiled windows exceed the host-cache budget after three surfaces.
  // Keep every pixel outside the window unchanged while eviction drains work.
  for(unsigned base:{0u,256u,512u,768u}) {
    hybrid.Begin(HybridColorKey{base,40,1600,1536,2,3,1500,157,1530});
    hybrid.End();
    Require(render.ReadEdram().bytes==original.bytes,"hybrid cache eviction changed EDRAM/counters");
    ++comparisons;
  }
  hybrid.LogStats();
  std::cout << "PASS hybrid HDR transfers: " << comparisons
            << " whole-EDRAM byte comparisons, 7e3/alpha, MSAA, wrap, windows and cache eviction\n";
}
void CheckHybridDraws(rex::gpu::d3d12::D3D12Provider& provider, rex::kernel::TitleRuntime& runtime, const XenosSettings& settings) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  const auto vertices=memory.SystemHeapAlloc(4096,4096,rex::kernel::kSystemHeapPhysical);
  Require(vertices!=0,"hybrid vertices");
  const float triangle[]{-1,-1,.5f,1, -1,3,.5f,1, 3,-1,.5f,1};
  std::memcpy(memory.TranslateVirtual(vertices),triangle,sizeof(triangle));
  std::vector<EdramSnapshot> expected;
  for (bool enabled:{false,true}) {
    Require(bool(GetNativeSettings().d3d12_hybrid_color.Set(enabled)),"hybrid color setting");
    Render render(provider,settings,watch);
    D3D12HybridColor classifier(render);
    auto load=[&](bool vertex) {
      auto code=RasterShader(vertex); for(auto& word:code) word=rex::byte_swap(word);
      return render.LoadShader(vertex?ShaderType::kVertex:ShaderType::kPixel,code.data(),uint32_t(code.size()));
    };
    auto* vs=load(true); auto* ps=load(false);
    RegisterFile regs;
    reg::SQ_PROGRAM_CNTL program{}; program.vs_num_reg=2; program.ps_num_reg=1;
    regs[uint32_t(Register::SQ_PROGRAM_CNTL)]=program.value;
    regs[uint32_t(Register::SQ_VS_CONST)]=0x000FF000; regs[uint32_t(Register::SQ_PS_CONST)]=0x000FF100;
    regs[uint32_t(Register::VGT_MAX_VTX_INDX)]=0xFFFFFF;
    regs[uint32_t(Register::RB_MODECONTROL)]=uint32_t(EDRAMMode::kColorDepth);
    regs[uint32_t(Register::RB_COLOR_MASK)]=15;
    VertexFetch fetch{}; fetch.type=FetchConstantType::kVertex;
    fetch.address=memory.GetPhysicalAddress(vertices)>>2; fetch.size=12;
    regs[uint32_t(Register::SHADER_CONSTANT_FETCH_00_0)]=fetch.dword_0;
    regs[uint32_t(Register::SHADER_CONSTANT_FETCH_00_1)]=fetch.dword_1;
    regs[uint32_t(Register::PA_CL_VTE_CNTL)]=0x3F;
    auto fp=[&](unsigned reg,float value){regs[reg]=std::bit_cast<uint32_t>(value);};
    fp(uint32_t(Register::PA_CL_VPORT_XSCALE),16); fp(uint32_t(Register::PA_CL_VPORT_XOFFSET),16);
    fp(uint32_t(Register::PA_CL_VPORT_YSCALE),-16); fp(uint32_t(Register::PA_CL_VPORT_YOFFSET),16);
    fp(uint32_t(Register::PA_CL_VPORT_ZSCALE),1);
    regs[uint32_t(Register::PA_SC_SCREEN_SCISSOR_BR)]=32|(32<<16);
    regs[uint32_t(Register::PA_SC_WINDOW_SCISSOR_TL)]=0x80000000|3|(5<<16);
    regs[uint32_t(Register::PA_SC_WINDOW_SCISSOR_BR)]=29|(27<<16);
    regs[uint32_t(Register::PA_SU_VTX_CNTL)]=1;
    reg::VGT_DRAW_INITIATOR initiator{}; initiator.prim_type=PrimitiveType::kTriangleList;
    regs[uint32_t(Register::VGT_DRAW_INITIATOR)]=initiator.value;
    reg::RB_BLENDCONTROL blend{}; blend.color_srcblend=blend.alpha_srcblend=BlendFactor::kOne;
    regs[uint32_t(Register::RB_BLENDCONTROL0)]=blend.value;
    unsigned comparison=0;
    for(unsigned msaa=0;msaa<3;++msaa) for(unsigned format:{3u,12u}) for(unsigned mode=0;mode<4;++mode) {
      auto initial=render.ReadEdram(); std::fill(initial.bytes.begin(),initial.bytes.end(),0);
      initial.sample_counting=true;
      SampleCounts seed{}; seed.fill(0xFFFFFFF0u);
      render.WriteEdram(initial); render.SetSampleCounts(seed,false);
      reg::RB_SURFACE_INFO surface{}; surface.surface_pitch=80; surface.msaa_samples=MSAASamples(msaa);
      regs[uint32_t(Register::RB_SURFACE_INFO)]=surface.value;
      reg::RB_COLOR_INFO color{}; color.color_format=ColorRenderTargetFormat(format);
      regs[uint32_t(Register::RB_COLOR_INFO)]=color.value;
      reg::RB_DEPTH_INFO depth{}; depth.depth_base=1024; depth.depth_format=DepthRenderTargetFormat::kD24FS8;
      regs[uint32_t(Register::RB_DEPTH_INFO)]=depth.value;
      reg::RB_DEPTHCONTROL dc{}; dc.z_enable=mode==1; dc.z_write_enable=mode==1; dc.zfunc=CompareFunction::kGreater;
      regs[uint32_t(Register::RB_DEPTHCONTROL)]=dc.value;
      reg::RB_COLORCONTROL cc{}; cc.alpha_func=mode==2?CompareFunction::kLess:CompareFunction::kAlways;
      cc.alpha_test_enable=mode==2; cc.alpha_to_mask_enable=mode==3;
      regs[uint32_t(Register::RB_COLORCONTROL)]=cc.value;
      fp(uint32_t(Register::RB_ALPHA_REF),.5f);
      // A retained span, a ROV route change, then a fresh import with a partial mask.
      for(unsigned draw=0;draw<3;++draw) {
        regs[uint32_t(Register::RB_COLOR_MASK)]=draw==2?5:15;
        auto b=blend; if(draw==1) b.color_srcblend=BlendFactor::kZero;
        regs[uint32_t(Register::RB_BLENDCONTROL0)]=b.value;
        if(!draw) {
          Require(classifier.Classify(regs,15).has_value(),"hybrid fixture is ineligible");
          Require(!classifier.Classify(regs,0) && !classifier.Classify(regs,255),"hybrid accepted disabled or multiple targets");
          auto unsupported=regs;
          unsupported[uint32_t(Register::RB_COLOR_INFO)]=0;
          Require(!classifier.Classify(unsupported,15),"hybrid accepted a format without a bridge");
          unsupported=regs; unsupported[uint32_t(Register::RB_BLENDCONTROL0)]=0;
          Require(!classifier.Classify(unsupported,15),"hybrid accepted unsupported blending");
          unsupported=regs;
          auto overlap=depth; overlap.depth_base=1;
          auto active=dc; active.z_enable=1;
          unsupported[uint32_t(Register::RB_DEPTH_INFO)]=overlap.value;
          unsupported[uint32_t(Register::RB_DEPTHCONTROL)]=active.value;
          Require(!classifier.Classify(unsupported,15),"hybrid accepted overlapping depth/color tiles");
        }
        const std::array<float,4> value{draw?31.8f:.251f,.003f,1.234f,draw?.75f:.25f};
        std::memcpy(&regs[uint32_t(Register::SHADER_CONSTANT_000_X)+256*4],value.data(),sizeof(value));
        render.Draw(regs, physical_memory,vs,ps,PrimitiveType::kTriangleList,3,nullptr);
        if(!draw) {
          render.Draw(regs, physical_memory,vs,ps,PrimitiveType::kTriangleList,3,nullptr);
          render.Flush(false); // Retain the host surface across recording arenas.
        }
      }
      auto actual=render.ReadEdram();
      if(!enabled) {
        if(!mode) {
          Require(std::any_of(actual.bytes.begin(),actual.bytes.begin()+xenos::kEDRAMSizeBytes,
              [](uint8_t value){return value!=0;}),"hybrid reference draw produced no pixels");
          SampleCounts counts{};
          std::memcpy(counts.data(),actual.bytes.data()+xenos::kEDRAMSizeBytes,sizeof(counts));
          const uint32_t total=seed[0]+4u*26u*22u*(1u<<msaa);
          Require(counts[0]==total && counts[4]==total,"MSAA passing counter overflow differs");
        }
        expected.push_back(std::move(actual));
      }
      else Require(actual.bytes==expected.at(comparison).bytes && actual.sample_counting==expected.at(comparison).sample_counting,
          "hybrid and ROV draw EDRAM/counters differ");
      ++comparison;
    }
  }
  Require(bool(GetNativeSettings().d3d12_hybrid_color.Set(false)),"reset hybrid color setting");
  memory.SystemHeapFree(vertices);
  std::cout<<"PASS hybrid/ROV draws: 24 whole-EDRAM/counter pairs, HDR formats, MSAA, alpha, depth, retained spans and route changes\n";
}
void CheckPendingContracts(Render& render, RegisterFile& regs,
    rex::kernel::TitleRuntime& runtime, const XenosSettings& settings, rex::gpu::Shader* vs, uint32_t output,
    rex::gpu::d3d12::D3D12Provider& provider) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  const uint32_t physical=memory.GetPhysicalAddress(output);
  Microsoft::WRL::ComPtr<ID3D12Fence> gate;
  Require(SUCCEEDED(provider.GetDevice()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate))),"test gate fence");
  Require(SUCCEEDED(provider.GetDirectQueue()->Wait(gate.Get(),1)),"queue test gate");
  std::mutex mutex; std::condition_variable cv; bool release=false, timed_out=false;
  // A bounded watchdog also releases the gate on an exception or regression.
  std::jthread watchdog([&] {
    std::unique_lock lock(mutex);
    timed_out=!cv.wait_for(lock,std::chrono::seconds(2),[&]{return release;});
    Require(SUCCEEDED(gate->Signal(1)),"release test gate");
  });
  auto draw=[&](uint32_t address,float value) {
    regs[uint32_t(Register::SHADER_CONSTANT_000_X)]=(address>>2)|(1u<<30);
    for(unsigned c=0;c<4;++c) regs[uint32_t(Register::SHADER_CONSTANT_000_X)+8+c]=std::bit_cast<uint32_t>(value);
    render.Draw(regs, physical_memory,vs,nullptr,PrimitiveType::kTriangleList,1,nullptr);
    render.Flush(false);
  };
  draw(physical,0.75f);
  *memory.TranslateVirtual<uint32_t*>(output)=0x12345678;
  draw(physical+16,0.875f); // Revalidate the CPU-written page with a new epoch.
  // Three recording arenas allow two queued batches and one active arena.
  // A disjoint guest read must leave both gated submissions in flight.
  render.SyncGuestRead(physical+4096,4,0xFF);
  render.SetSampleCounts({},false); // Current EDRAM work has no guest writeback.
  const auto submitted = render.performance().submissions;
  { std::lock_guard lock(mutex); release=true; } cv.notify_all(); watchdog.join();
  Require(!timed_out,"Flush(false) or disjoint read waited for pending GPU writebacks");
  render.CompleteGuestWrites(kGuestSyncEvent,0);
  Require(render.performance().submissions == submitted,
      "guest publication submitted unrelated current EDRAM work");
  const std::array<float,4> pending{.875f,.875f,.875f,.875f};
  Require(!std::memcmp(memory.TranslatePhysical(physical+16),pending.data(),16),
      "guest publication did not retire earlier writeback batches");
  draw(physical+16,0.125f); // Later overlapping submission must win.
  // Reuse all three slots; the gate guarantees real pending resource lifetimes.
  render.SetSampleCounts({},false); render.Flush(false);
  render.SyncGuestRead(physical+16,16,0xFF);
  Require(*memory.TranslateVirtual<uint32_t*>(output)==0x12345678,"stale readback overwrote CPU epoch");
  const std::array<float,4> final{.125f,.125f,.125f,.125f};
  Require(!std::memcmp(memory.TranslatePhysical(physical+16),final.data(),16),"overlapping serial publication order");
  draw(physical+32,0.25f);
  const SampleCounts counts{1,2,3,4,5,6,7,8};
  render.SetSampleCounts(counts,false);
  Require(render.ReadSampleCounts(false)==counts,"counter readback reused live staging");
  render.CompleteGuestWrites(kGuestSyncEvent,0);

  std::cout<<"PASS gated in-flight writebacks: disjoint read, ring reuse, CPU epochs, overlap order, counters, events\n";
}
void CheckStagingGrowth(Render& render, RegisterFile& regs,
    rex::kernel::TitleRuntime& runtime, const XenosSettings& settings, rex::gpu::Shader* vs) {
  auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
  auto& physical_memory=runtime.GetPhysicalMemory();
  auto& watch=runtime.GetPhysicalWriteWatch();
  constexpr uint32_t bytes=17u<<20;
  const auto allocation=memory.SystemHeapAlloc(bytes,4096,rex::kernel::kSystemHeapPhysical);
  Require(allocation!=0,"large staging allocation");
  std::memset(memory.TranslateVirtual(allocation),0xCD,bytes);
  MemExportStream stream;
  std::memcpy(&stream,&regs[uint32_t(Register::SHADER_CONSTANT_000_X)],16);
  stream.base_address=memory.GetPhysicalAddress(allocation)>>2;
  stream.index_count=bytes/16;
  std::memcpy(&regs[uint32_t(Register::SHADER_CONSTANT_000_X)],&stream,16);
  render.Draw(regs, physical_memory,vs,nullptr,PrimitiveType::kTriangleList,1,nullptr);
  render.Flush(false);
  // Change the extent again before the first large staging buffer retires.
  stream.index_count=1;
  std::memcpy(&regs[uint32_t(Register::SHADER_CONSTANT_000_X)],&stream,16);
  render.Draw(regs, physical_memory,vs,nullptr,PrimitiveType::kTriangleList,1,nullptr);
  render.CompleteGuestWrites(kGuestSyncPacket,0);
  Require(!std::memcmp(memory.TranslateVirtual(allocation),&regs[uint32_t(Register::SHADER_CONSTANT_000_X)+8],16),"grown staging data");
  const auto* result=memory.TranslateVirtual<const uint8_t*>(allocation);
  for(uint32_t i=16;i<bytes;++i) Require(result[i]==0xCD,"grown staging padding or offsets");
  memory.SystemHeapFree(allocation);
  std::cout<<"PASS staging overflow/growth: 17 MiB checked byte-for-byte\n";
}
}
int main(int argc, char** argv) {
  try {
    Require(argc >= 3, "usage: perf OUTPUT export|resolve|sync|none [iterations=4096] [scale=1] [instrument=1] [contracts] [pipeline_threads]");
    const std::filesystem::path out=argv[1]; std::filesystem::create_directories(out);
    const std::string mode=argv[2];
    const unsigned iterations=argc>3?std::stoul(argv[3]):4096;
    const unsigned scale=argc>4?std::stoul(argv[4]):1;
    const bool measured=argc<=5 || std::stoi(argv[5])!=0;
    Require(iterations>0,"positive iteration count");
    Require(mode=="export"||mode=="resolve"||mode=="sync"||mode=="none"||mode=="batch","unknown workload");
    std::vector<std::string> options{
        "--app.user_root="+rex::string::PathToUTF8(out/"user"),
        "--app.config_file=",
        "--log.file_name="+rex::string::PathToUTF8(std::filesystem::absolute(out/"runtime.log")),
        "--gpu.native.stats="+(measured?std::string("true"):std::string("false"))};
    // CheckTextureViews requires one recording arena for all 6000 draws.
    // Isolate capacity flushes from the hardware backend's voluntary submits.
    if(argc>6 && std::string(argv[6])=="texture-contracts")
      options.emplace_back("--gpu.native.eager_submit=0");
    if(argc>7)options.emplace_back("--gpu.native.pipeline_threads="+std::string(argv[7]));
    if(argc>8)options.emplace_back("--gpu.native.d3d12_striped_sample_counts="+std::string(argv[8]));
    if(scale>1) {
      options.emplace_back("--gpu.native.enhanced=true");
      options.emplace_back("--gpu.native.scale_x="+std::to_string(scale));
      options.emplace_back("--gpu.native.scale_y="+std::to_string(scale));
    }
    auto* module=static_cast<rex::IModule*>(ReXCreateInterface(rex::IModule::kInterface.name,rex::IModule::kInterface.version));
    Require(module!=nullptr,"linked Native module");
    x360n::GPUProbeApp app(out,"rexgpu-native","native-d3d12",module);
    const auto initialized=app.Init(rex::CLIArgList::Parse(options));
    if(!initialized)throw std::runtime_error(initialized.error().GetDescription());
    auto& driver=static_cast<rex::gpu::XenosGraphicsDriverBase&>(app.GetProbeDriver());
    const auto surface=driver.SetSurface({});
    if(!surface)throw std::runtime_error(surface.error().GetDescription());
    const auto& settings=static_cast<const XenosSettings&>(driver);
    if(scale>1)rex::chrono::FrameTiming::ActivateNative();
    Require(GetNativeQualitySettings().scale_x==scale,"requested Enhanced scale is inactive");
    rex::kernel::TitleRuntime runtime(rex::ppc::PPCImage{});
    Require(bool(runtime.GetTitlePaths().game_root.Set(out)),"benchmark game path");
    Require(bool(runtime.GetTitlePaths().entry.Set(std::string{})),"benchmark entry path");
    const auto loaded=runtime.Load();
    if(!loaded)throw std::runtime_error(loaded.error().GetDescription());
    auto& memory=static_cast<rex::kernel::GuestAddressSpace&>(runtime.GetGuestHeap());
    auto& physical_memory=runtime.GetPhysicalMemory();
    auto& watch=runtime.GetPhysicalWriteWatch();
    auto* provider=static_cast<rex::gpu::d3d12::D3D12Provider*>(driver.GetProvider());
    Require(provider!=nullptr,"requested graphics provider");
    const auto output=memory.SystemHeapAlloc(1<<20,4096,rex::kernel::kSystemHeapPhysical);
    const auto vertices=memory.SystemHeapAlloc(4096,4096,rex::kernel::kSystemHeapPhysical);
    Require(output&&vertices,"physical allocations");
    const uint32_t physical=memory.GetPhysicalAddress(output);
    std::memset(memory.TranslateVirtual(output),0xCD,1<<20);
    {
      Render render(*provider,settings,watch);
      if (argc > 6 && std::string(argv[6]) == "contracts") {
        render.Flush(true);
        const auto before = render.performance().submissions;
        for (unsigned i = 0; i < 8; ++i) {
          render.D3D12Render::Flush(D3D12Render::kFlushPresent);
          render.Flush(true);
        }
        Require(render.performance().submissions == before, "empty present/drain submitted GPU work");
        const SampleCounts counts{1, 2, 3, 4, 5, 6, 7, 8};
        render.SetSampleCounts(counts, false);
        render.Flush(false);
        Require(render.performance().submissions == before + 1, "real GPU commands were skipped");
        Require(render.ReadSampleCounts(false) == counts, "empty drain lost pending GPU results");
        std::cout << "PASS empty present/drain avoids submissions and preserves real work\n";
      }
      RegisterFile draw, resolve;
      reg::SQ_PROGRAM_CNTL program{}; program.vs_num_reg=2; program.ps_num_reg=1;
      draw[uint32_t(Register::SQ_PROGRAM_CNTL)]=program.value;
      draw[uint32_t(Register::VGT_MAX_VTX_INDX)]=0xFFFFFF;
      draw[uint32_t(Register::RB_MODECONTROL)]=uint32_t(EDRAMMode::kNoOperation);
      draw[uint32_t(Register::SQ_VS_CONST)]=0x000FF000; draw[uint32_t(Register::SQ_PS_CONST)]=0x000FF100;
      MemExportStream stream{}; stream.base_address=physical>>2; stream.const_0x1=1;
      stream.const_0x4b000000=0x4B000000; stream.format=ColorFormat::k_32_32_32_32_FLOAT;
      stream.num_format=SurfaceNumberFormat::kFloat; stream.const_0x4b0=0x4B0;
      stream.index_count=1; stream.const_0x96=0x96;
      const std::array<float,4> data{.25f,.5f,.75f,1.f};
      std::memcpy(&draw[uint32_t(Register::SHADER_CONSTANT_000_X)],&stream,16);
      draw[uint32_t(Register::SHADER_CONSTANT_000_X)+5]=std::bit_cast<uint32_t>(1.f);
      std::memcpy(&draw[uint32_t(Register::SHADER_CONSTANT_000_X)+8],data.data(),16);
      auto shader=ExportShader();
      for(auto& word:shader) word=rex::byte_swap(word);
      auto* vs=render.LoadShader(ShaderType::kVertex,shader.data(),uint32_t(shader.size()));
      const float xy[]{0,0,32,0,0,32}; std::memcpy(memory.TranslateVirtual(vertices),xy,sizeof(xy));
      VertexFetch fetch{}; fetch.type=FetchConstantType::kVertex;
      fetch.address=memory.GetPhysicalAddress(vertices)>>2; fetch.size=6;
      resolve[uint32_t(Register::SHADER_CONSTANT_FETCH_00_0)]=fetch.dword_0;
      resolve[uint32_t(Register::SHADER_CONSTANT_FETCH_00_1)]=fetch.dword_1;
      resolve[uint32_t(Register::RB_MODECONTROL)]=uint32_t(EDRAMMode::kCopy);
      resolve[uint32_t(Register::RB_SURFACE_INFO)]=80;
      resolve[uint32_t(Register::PA_SC_WINDOW_SCISSOR_TL)]=0x80000000;
      resolve[uint32_t(Register::PA_SC_WINDOW_SCISSOR_BR)]=32|(32<<16);
      resolve[uint32_t(Register::PA_SC_SCREEN_SCISSOR_BR)]=32|(32<<16);
      resolve[uint32_t(Register::RB_COPY_DEST_BASE)]=physical+4096;
      resolve[uint32_t(Register::RB_COPY_DEST_PITCH)]=32|(32<<16);
      resolve[uint32_t(Register::RB_COPY_DEST_INFO)]=uint32_t(TextureFormat::k_8_8_8_8)<<7;
      reg::RB_COPY_CONTROL control{}; control.copy_command=CopyCommand(1);
      resolve[uint32_t(Register::RB_COPY_CONTROL)]=control.value;
      auto workload=[&](unsigned i) {
        if(mode=="resolve") {
          resolve[uint32_t(Register::RB_COPY_DEST_BASE)]=physical+4096+(i%8)*4096;
          render.Resolve(resolve, physical_memory);
        } else if(mode!="none") {
          // Adjacent and overlapping writes, within and across submissions.
          draw[uint32_t(Register::SHADER_CONSTANT_000_X)]=((physical+(i%8)*16)>>2)|(1u<<30);
          render.Draw(draw, physical_memory,vs,nullptr,PrimitiveType::kTriangleList,1,nullptr);
        } else render.SetSampleCounts({},false);
        if(mode!="batch") render.Flush(false);
        if(mode=="sync") render.SyncGuestRead(physical,128,0xFF);
      };
      for(unsigned i=0;i<64;++i) workload(i);
      render.Flush(true);
      const auto before=render.performance();
      const auto cpu=CpuNs();
      const auto start=std::chrono::steady_clock::now();
      std::vector<double> frames;
      for(unsigned i=0;i<iterations;++i) {
        const auto frame=std::chrono::steady_clock::now(); workload(i);
        frames.push_back(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-frame).count());
      }
      render.CompleteGuestWrites(kGuestSyncPacket,0);
      render.Flush(true);
      const auto wall=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
      const auto cpu_ns=CpuNs()-cpu;
      const auto video=VideoMemory(*provider);
      const auto counters=render.performance();
      if(mode=="export"||mode=="sync"||mode=="batch") for(unsigned i=0;i<8;++i)
        Require(!std::memcmp(memory.TranslatePhysical(physical+i*16),data.data(),16),"MEMEXPORT byte equality");
      if(mode=="resolve") for(unsigned i=0;i<8*4096;++i)
        Require(memory.TranslatePhysical<const uint8_t*>(physical+4096)[i]==0,"resolve byte equality");
      std::ofstream bytes(out/"bytes.bin",std::ios::binary);
      bytes.write(memory.TranslatePhysical<const char*>(physical),1<<20);
      std::sort(frames.begin(),frames.end());
      auto pct=[&](double q){return frames[std::min(frames.size()-1,size_t(std::ceil(q*frames.size()))-1)];};
      double low=0; const size_t n=std::max(size_t(1),(frames.size()+99)/100);
      for(size_t i=0;i<n;++i) low+=frames[frames.size()-1-i];
      std::ofstream json(out/"metrics.json");
      json<<"{\"mode\":\""<<mode<<"\",\"scale\":"<<scale<<",\"iterations\":"<<iterations
          <<",\"wall_ms\":"<<wall<<",\"cpu_ms\":"<<cpu_ns/1e6
          <<",\"p50_ms\":"<<pct(.50)<<",\"p95_ms\":"<<pct(.95)<<",\"p99_ms\":"<<pct(.99)
          <<",\"synthetic_1pct_low\":"<<1000*n/low
          <<",\"submissions\":"<<counters.submissions-before.submissions<<",\"waits\":"<<counters.waits-before.waits
          <<",\"blocked_waits\":"<<counters.waits-before.waits
          <<",\"wait_ms\":"<<(counters.wait_ns-before.wait_ns)/1e6
          <<",\"submit_ms\":null,\"gpu_ms\":"<<(counters.gpu_frequency?double(counters.gpu_ticks-before.gpu_ticks)*1000/counters.gpu_frequency:0)
          <<",\"gpu_samples\":"<<counters.gpu_samples-before.gpu_samples
          <<",\"readbacks\":null,\"readback_bytes\":null,\"buffers\":null,\"peak_buffer_bytes\":null"
          <<",\"vram_usage_bytes\":"<<video.CurrentUsage<<",\"vram_budget_bytes\":"<<video.Budget<<"}\n";
      std::cout<<"PASS "<<mode<<" iterations="<<iterations<<" wall_ms="<<wall<<" waits="<<counters.waits-before.waits<<"\n";
      if(argc>6 && std::string(argv[6])=="contracts") {
        CheckPendingContracts(render,draw,runtime, settings,vs,output,*provider);
        CheckStagingGrowth(render,draw,runtime, settings,vs);
        CheckResolveContracts(render,resolve,runtime, settings,output);
        CheckPipelineInitialization(*provider,runtime, settings,draw,resolve,out);
      }
      if(argc>6 && std::string(argv[6])=="cache-contracts")
        CheckPipelineInitialization(*provider,runtime, settings,draw,resolve,out);
      if(argc>6 && std::string(argv[6])=="texture-contracts")
        CheckTextureViews(render,draw,runtime, settings,output);
      if(argc>6 && std::string(argv[6])=="index-contracts")
        CheckResidentIndices(render,draw,resolve,runtime, settings,output);
      if(argc>6 && std::string(argv[6])=="hybrid-contracts")
        CheckHybridTransfers(render);
      if(argc>6 && std::string(argv[6])=="constant-contracts") {
        CheckConstantUploads(render,draw,runtime, settings,output);
        CheckResidentIndices(render,draw,resolve,runtime, settings,output,true);
      }
    }
    if(argc>6 && std::string(argv[6])=="hybrid-contracts") CheckHybridDraws(*provider,runtime, settings);
    if(argc>6) for(unsigned i=0;i<3;++i) {
      Render recreated(*provider,settings,watch); recreated.SetSampleCounts({},false); recreated.Flush(false);
    }
    memory.SystemHeapFree(output); memory.SystemHeapFree(vertices);
    runtime.Unload(rex::kernel::TitleUnloadReason::kAppStop); app.Shutdown();
    return 0;
  } catch(const std::exception& error) {std::cerr<<"FAIL "<<error.what()<<"\n";return 1;}
}
