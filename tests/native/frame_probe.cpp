// Synthetic multi-frame workload of the real Native or Xenos plugin, for frame capture
// and replay contracts on any host: per frame the CPU rewrites the vertex
// buffer, a rasterized draw writes EDRAM (never cleared: half of every later
// frame comes only from EDRAM persisted from frames 0-1), a ZPD query reads sample counters, a
// resolve copies EDRAM to guest memory, a visibility-tested draw follows while
// that result is unpublished, and XE_SWAP presents the resolve offscreen.
//   x360n_native_frame_probe OUTPUT d3d12|vulkan FRAMES [--draws N --resolves K]
//       [--no-sample-counts] [cvar=value...]
// --xenos before other options selects Xenos. Use gpu.xenos.readback_resolve=full for
// CPU-visible pixels at the same boundary as Native. --edram-base N selects
// the guest render target base, including high and wrapping 40 MiB addresses.
// --clear-after-resolve with --no-sample-counts checks a cleared, undrawn pixel
// in later frames instead of persistence at that pixel.
// --pipeline-cache with --xenos and >=32 extra draws exercises 32 equivalent
// shader variants and persistent pipeline restoration; prints CPU wall times.
// --minmax-blend checks source factors for MIN/MAX and subsequent blend reset.
// --vertex-aliases exercises upper address bits of draw and resolve fetches.
// --depth-bias checks a tiny absolute float24 decal offset at 1x/2x/4x MSAA.
// --depth-alias checks color writes to stencil bits with read-only aliased depth.
// --resolved-indices draws two triangle fans per frame, each from 16-bit indices that a
// resolve wrote over the same range earlier in the frame, before any guest sync.
// --no-sample-counts leaves out the ZPD query and the visibility-tested draw
// (no ROV sample counting), to isolate that path when diagnosing a host.
// --lazy-access reads the published scanout image from four CPU threads through
// every accessible physical view after a partial CPU write, while another thread
// reads resolve targets during each frame; with native_lazy_resolve=true the
// image must still be unreadable in every view first (the read-watch fault path)
// and stale in the unwatched physical view (negative control).
// Prints each frame's scanout hash; no title data is involved.
#include "probe_main.h"
#include "../../src/native/capture/capture_format.h"
#include "../../src/gpu_probe_app.h"
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/heap.h>
#include <rex/ppc/image.h>
#include <rex/string/text.h>
#include <rex/settings_registry.h>
#include <rex/xenos/register.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/ucode.h>
#include <rex/xenos/texture.h>
#include <rex/memory.h>
#include <rex/memory/virtual_memory.h>
#include <gpu/xenos/xenos_graphics_driver_base.h>
#include <gpu/xenos/command_processor.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
using namespace rex::xenos;
namespace {
void Require(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
uint32_t Packet(uint32_t opcode, uint32_t count) { return 0xC0000000 | ((count - 1) << 16) | (opcode << 8); }
// VS: vfetch r0 from fetch constant 0, oPos = r0. PS: oC0 = c0.
std::vector<uint32_t> RasterShader(bool vertex, uint32_t constant = 0) {
  using namespace ucode;
  const uint64_t alloc = (uint64_t(vertex ? AllocType::kVsPosition : AllocType::kPsColors) << 41) |
      (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  const uint64_t exec = 1 | (uint64_t(vertex ? 2 : 1) << 12) | (uint64_t(vertex) << 16) |
      (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  std::vector<uint32_t> code{uint32_t(alloc), uint32_t(alloc >> 32) | uint32_t(exec << 16), uint32_t(exec >> 16)};
  if (vertex) code.insert(code.end(), {(1u << 12) | (1u << 19),
      0x688u | (1u << 13) | (uint32_t(VertexFormat::k_32_32_32_32_FLOAT) << 16), 4});
  code.insert(code.end(), {(vertex ? 62u : 0u) | (1u << 15) | (15u << 16), 0,
      (uint32_t(AluVectorOpcode::kMax) << 24) | (vertex ? (1u << 16) | (1u << 8) | (3u << 30) :
          (constant << 16) | (constant << 8))});
  return code;
}
constexpr uint32_t kSide = 32;
// Optional game-like load per frame: extra_draws rasterized draws in
// extra_resolves groups, each group followed by a resolve into its own guest
// buffer (results the next guest sync publishes), before the ZPD/scanout part.
void Run(rex::gpu::IXenosGraphicsDriver& gpu, rex::kernel::GuestAddressSpace& memory, uint32_t frames,
         uint32_t extra_draws, uint32_t extra_resolves, bool sample_counts, uint32_t edram_base,
         bool clear_after_resolve, bool pipeline_cache, bool minmax_blend, bool vertex_aliases,
         bool depth_bias, bool depth_unorm, bool color64, bool depth_alias, bool resolved_indices,
         bool lazy_access, bool lazy) {
  const auto ring = memory.SystemHeapAlloc(2u << 20, 4096, rex::kernel::kSystemHeapPhysical);
  const auto vertices = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  const auto decal = (depth_bias || depth_alias) ? memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical) : 0;
  const auto rect = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  const auto image = memory.SystemHeapAlloc(kSide * kSide * 4, 4096, rex::kernel::kSystemHeapPhysical);
  const auto reports = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  const auto done = memory.SystemHeapAlloc(4096, 4096, rex::kernel::kSystemHeapPhysical);
  const auto targets = memory.SystemHeapAlloc(std::max(1u, extra_resolves) * kSide * kSide * 4, 4096, rex::kernel::kSystemHeapPhysical);
  const auto indices = resolved_indices ? memory.SystemHeapAlloc(kSide * kSide * 4, 4096, rex::kernel::kSystemHeapPhysical) : 0;
  Require(ring && vertices && rect && image && reports && done && targets, "frame probe allocations");
  Require(!resolved_indices || indices, "resolved index allocation");
  Require(!(depth_bias || depth_alias) || decal, "decal fixture allocation");
  std::memset(memory.TranslateVirtual(done), 0, 4);
  const float xy[]{0, 0, float(kSide), 0, 0, float(kSide)};
  std::memcpy(memory.TranslateVirtual(rect), xy, sizeof(xy));
  gpu.InitializeRingBuffer(memory.GetPhysicalAddress(ring), 19);
  auto* marker = memory.TranslateVirtual<volatile uint32_t*>(done);
  // Host views of the same physical bytes, accessible before any watch is armed.
  const auto views_of = [&](uint32_t guest) {
    std::vector<uint8_t*> views{memory.TranslateVirtual<uint8_t*>(guest)};
    for (uint32_t base : {0xA0000000u, 0xC0000000u}) {
      auto* view = memory.TranslateVirtual<uint8_t*>(base | memory.GetPhysicalAddress(guest));
      size_t length = 0; rex::memory::PageAccess access{};
      if (view != views[0] && rex::memory::QueryProtect(view, length, access) &&
          access != rex::memory::PageAccess::kNoAccess) views.push_back(view);
    }
    return views;
  };
  const auto image_views = lazy_access ? views_of(image) : std::vector<uint8_t*>{};
  const auto target_views = lazy_access ? views_of(targets) : std::vector<uint8_t*>{};
  Require(!lazy_access || (image_views.size() >= 2 && extra_resolves), "--lazy-access needs an alias view and --resolves");
  uint32_t write = 0;
  for (uint32_t frame = 0; frame < frames; ++frame) {
    // Reads resolve targets while the frame records, submits and publishes them: values are
    // racy by design, only the final contents are compared (with or without lazy resolve).
    std::atomic<bool> frame_done{false};
    std::thread racing_reader;
    if (lazy_access) racing_reader = std::thread([&] {
      uint64_t sum = 0;
      for (unsigned i = 0; !frame_done.load(); ++i) {
        const auto* view = target_views[i % target_views.size()];
        for (uint32_t offset = 0; offset < extra_resolves * kSide * kSide * 4; offset += 4096) sum += view[offset];
      }
      static_cast<void>(sum);
    });
    rex::ScopeGuard join_reader([&] { frame_done = true; if (racing_reader.joinable()) racing_reader.join(); });
    const auto frame_start = pipeline_cache ? std::chrono::steady_clock::now() :
        std::chrono::steady_clock::time_point{};
    // CPU-written vertex data that changes every frame.
    // Frames 0-1 draw only the upper-left half, later frames only the
    // lower-right half (varying with the frame): the upper-left half of every
    // later scanout exists only in EDRAM persisted from earlier frames.
    const float shift = float(frame % 4) * 0.125f;
    const float triangle_early[]{-1, -1, .5f, 1, 1, -1, .5f, 1, -1, 1, .5f, 1};
    const float triangle_late[]{1, 1 - shift, .5f, 1, -1 + shift, 1, .5f, 1, 1, -1, .5f, 1};
    const float* triangle = frame < 2 ? triangle_early : triangle_late;
    std::memcpy(memory.TranslateVirtual(vertices), triangle, sizeof(triangle_early));
    if (depth_bias) {
      std::array<float, 12> base;
      std::memcpy(base.data(), triangle, sizeof(triangle_early));
      for (unsigned i : {2u, 6u, 10u}) base[i] = 0x1p-7f;
      std::memcpy(memory.TranslateVirtual(vertices), base.data(), sizeof(base));
      for (unsigned i : {2u, 6u, 10u}) base[i] += depth_unorm ? 0x1p-14f : 0x1p-26f;
      std::memcpy(memory.TranslateVirtual(decal), base.data(), sizeof(base));
    }
    if (resolved_indices) {
      // Fan vertices 0-2 cover the lower-left half, 3-5 the upper-right one; 6-8 the surface.
      const float fan[]{-1,-1,.5f,1, 1,-1,.5f,1, -1,1,.5f,1, 1,1,.5f,1, -1,1,.5f,1, 1,-1,.5f,1,
                        -1,-1,.5f,1, 3,-1,.5f,1, -1,3,.5f,1};
      std::memcpy(memory.TranslateVirtual(vertices), fan, sizeof(fan));
    }
    if (depth_alias) {
      std::array<float, 12> base{-1,-1,.25f,1, 3,-1,.25f,1, -1,3,.25f,1};
      std::memcpy(memory.TranslateVirtual(vertices), base.data(), sizeof(base));
      for (unsigned i : {2u, 6u, 10u}) base[i] = frame & 1 ? .125f : .75f;
      std::memcpy(memory.TranslateVirtual(decal), base.data(), sizeof(base));
    }
    std::vector<uint32_t> words;
    auto set = [&](uint32_t index, uint32_t value) { words.insert(words.end(), {index, value}); };
    auto fp = [&](uint32_t index, float value) { set(index, std::bit_cast<uint32_t>(value)); };
    auto load = [&](bool vertex, uint32_t constant = 0) {
      const auto shader = RasterShader(vertex, constant);
      words.insert(words.end(), {Packet(PM4_IM_LOAD_IMMEDIATE, uint32_t(shader.size() + 2)), uint32_t(!vertex), uint32_t(shader.size())});
      words.insert(words.end(), shader.begin(), shader.end());
    };
    auto vertex_fetch = [&](uint32_t address, uint32_t dwords) {
      VertexFetch fetch{}; fetch.type = FetchConstantType::kVertex;
      const uint32_t alias = vertex_aliases ? uint32_t(frame % 7 + 1) << 29 : 0;
      fetch.address = (address | alias) >> 2; fetch.size = dwords;
      set(static_cast<uint32_t>(Register::SHADER_CONSTANT_FETCH_00_0), fetch.dword_0); set(static_cast<uint32_t>(Register::SHADER_CONSTANT_FETCH_00_1), fetch.dword_1);
    };
    reg::SQ_PROGRAM_CNTL program{}; program.vs_num_reg = 1; set(static_cast<uint32_t>(Register::SQ_PROGRAM_CNTL), program.value);
    set(static_cast<uint32_t>(Register::VGT_MAX_VTX_INDX), 0xFFFFFF);
    set(static_cast<uint32_t>(Register::RB_MODECONTROL), uint32_t(EDRAMMode::kColorDepth));
    set(static_cast<uint32_t>(Register::RB_SURFACE_INFO), 80); set(static_cast<uint32_t>(Register::RB_COLOR_MASK), 15); set(static_cast<uint32_t>(Register::RB_COLOR_INFO), edram_base);
    if (color64) {
      reg::RB_COLOR_INFO info{};
      info.color_base = edram_base;
      info.color_format = ColorRenderTargetFormat::k_16_16_16_16_FLOAT;
      set(static_cast<uint32_t>(Register::RB_COLOR_INFO), info.value);
    }
    set(static_cast<uint32_t>(Register::RB_DEPTHCONTROL), 0); set(static_cast<uint32_t>(Register::RB_DEPTH_INFO), 0);
    if (depth_bias || depth_alias) {
      reg::RB_SURFACE_INFO surface{}; surface.surface_pitch = 80;
      // Exercise all six directed changes between 1x, 2x and 4x views.
      constexpr MSAASamples samples[]{MSAASamples::k1X, MSAASamples::k2X, MSAASamples::k1X,
          MSAASamples::k4X, MSAASamples::k2X, MSAASamples::k4X, MSAASamples::k1X};
      surface.msaa_samples = samples[frame % std::size(samples)];
      set(static_cast<uint32_t>(Register::RB_SURFACE_INFO), surface.value);
      reg::RB_DEPTH_INFO depth{}; depth.depth_base = depth_alias ? edram_base : 64;
      depth.depth_format = depth_unorm ? DepthRenderTargetFormat::kD24S8 : DepthRenderTargetFormat::kD24FS8;
      set(static_cast<uint32_t>(Register::RB_DEPTH_INFO), depth.value);
      reg::PA_CL_CLIP_CNTL clip{}; clip.dx_clip_space_def = 1;
      set(static_cast<uint32_t>(Register::PA_CL_CLIP_CNTL), clip.value);
      set(static_cast<uint32_t>(Register::PA_SU_SC_MODE_CNTL), 0);
    }
    reg::RB_BLENDCONTROL blend{};
    // Accumulate: the scanout depends on every earlier frame's EDRAM contents.
    blend.color_srcblend = blend.alpha_srcblend = BlendFactor::kOne;
    blend.color_destblend = blend.alpha_destblend = BlendFactor::kZero;
    set(static_cast<uint32_t>(Register::RB_BLENDCONTROL0), blend.value);
    set(static_cast<uint32_t>(Register::PA_CL_VTE_CNTL), 0x3F);
    fp(static_cast<uint32_t>(Register::PA_CL_VPORT_XSCALE), kSide / 2.0f); fp(static_cast<uint32_t>(Register::PA_CL_VPORT_XOFFSET), kSide / 2.0f);
    fp(static_cast<uint32_t>(Register::PA_CL_VPORT_YSCALE), -float(kSide) / 2); fp(static_cast<uint32_t>(Register::PA_CL_VPORT_YOFFSET), kSide / 2.0f);
    fp(static_cast<uint32_t>(Register::PA_CL_VPORT_ZSCALE), 1); fp(static_cast<uint32_t>(Register::PA_CL_VPORT_ZOFFSET), 0);
    set(static_cast<uint32_t>(Register::PA_SC_SCREEN_SCISSOR_TL), 0); set(static_cast<uint32_t>(Register::PA_SC_SCREEN_SCISSOR_BR), kSide | (kSide << 16));
    set(static_cast<uint32_t>(Register::PA_SC_WINDOW_SCISSOR_TL), 0x80000000); set(static_cast<uint32_t>(Register::PA_SC_WINDOW_SCISSOR_BR), kSide | (kSide << 16));
    set(static_cast<uint32_t>(Register::PA_SU_VTX_CNTL), 1);
    std::array<float, 4> color{float(frame % 7 + 1) / 8, float(frame % 3) / 4, frame < 2 ? 1.0f : 0.25f, 1};
    if (minmax_blend) color = (frame % 4) >= 2 ?
        std::array<float, 4>{.75f, .25f, .25f, .25f} :
        std::array<float, 4>{.75f, .5f, .25f, .5f};
    if (depth_bias) color = {.75f,.25f,.25f,1};
    for (unsigned c = 0; c < 4; ++c) fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + 256 * 4 + c, color[c]);
    if (pipeline_cache) for (unsigned i = 1; i < 32; ++i)
      for (unsigned c = 0; c < 4; ++c) fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + (256 + i) * 4 + c, color[c]);
    vertex_fetch(memory.GetPhysicalAddress(vertices), 12);
    load(true); load(false);
    reg::VGT_DRAW_INITIATOR draw{}; draw.prim_type = PrimitiveType::kTriangleList;
    draw.source_select = SourceSelect::kAutoIndex; draw.num_indices = 3;
    auto resolve_to = [&](uint32_t dest) {
      vertex_fetch(memory.GetPhysicalAddress(rect), 6);
      set(static_cast<uint32_t>(Register::RB_MODECONTROL), uint32_t(EDRAMMode::kCopy));
      set(static_cast<uint32_t>(Register::RB_COPY_DEST_BASE), dest);
      set(static_cast<uint32_t>(Register::RB_COPY_DEST_PITCH), kSide | (kSide << 16));
      set(static_cast<uint32_t>(Register::RB_COPY_DEST_INFO), uint32_t(TextureFormat::k_8_8_8_8) << 7);
      reg::RB_COPY_CONTROL copy{}; copy.copy_command = CopyCommand(1);
      set(static_cast<uint32_t>(Register::RB_COPY_CONTROL), copy.value);
      reg::VGT_DRAW_INITIATOR rect_draw = draw; rect_draw.prim_type = PrimitiveType::kRectangleList;
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), rect_draw.value});
      set(static_cast<uint32_t>(Register::RB_MODECONTROL), uint32_t(EDRAMMode::kColorDepth));
      vertex_fetch(memory.GetPhysicalAddress(vertices), 12);
    };
    for (uint32_t group = 0; group < extra_resolves; ++group) {
      for (uint32_t i = group * extra_draws / extra_resolves; i < (group + 1) * extra_draws / extra_resolves; ++i) {
        const uint32_t constant = pipeline_cache ? i % 32 : 0;
        if (pipeline_cache) load(false, constant);
        fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + (256 + constant) * 4, float((frame + i) % 8) / 8);
        words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
      }
      resolve_to(memory.GetPhysicalAddress(targets) + group * kSide * kSide * 4);
    }
    if (pipeline_cache) load(false);
    if (depth_bias) {
      reg::RB_DEPTHCONTROL depth{};
      depth.z_enable = depth.z_write_enable = 1; depth.zfunc = CompareFunction::kAlways;
      set(static_cast<uint32_t>(Register::RB_DEPTHCONTROL), depth.value);
      const float base_color[]{.25f,.25f,.75f,1};
      for (unsigned c = 0; c < 4; ++c) fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + 256 * 4 + c, base_color[c]);
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
      depth.zfunc = CompareFunction::kLessEqual;
      set(static_cast<uint32_t>(Register::RB_DEPTHCONTROL), depth.value);
      reg::PA_SU_SC_MODE_CNTL mode{};
      mode.poly_offset_front_enable = mode.poly_offset_back_enable = 1;
      set(static_cast<uint32_t>(Register::PA_SU_SC_MODE_CNTL), mode.value);
      fp(static_cast<uint32_t>(Register::PA_SU_POLY_OFFSET_FRONT_SCALE), 0);
      fp(static_cast<uint32_t>(Register::PA_SU_POLY_OFFSET_BACK_SCALE), 0);
      fp(static_cast<uint32_t>(Register::PA_SU_POLY_OFFSET_FRONT_OFFSET), depth_unorm ? -0x1p-13f : -0x1p-26f);
      fp(static_cast<uint32_t>(Register::PA_SU_POLY_OFFSET_BACK_OFFSET), depth_unorm ? -0x1p-13f : -0x1p-26f);
      vertex_fetch(memory.GetPhysicalAddress(decal), 12);
    }
    if (depth_alias) {
      vertex_fetch(memory.GetPhysicalAddress(rect), 6);
      set(static_cast<uint32_t>(Register::RB_MODECONTROL), uint32_t(EDRAMMode::kCopy));
      set(static_cast<uint32_t>(Register::RB_COPY_DEST_BASE), memory.GetPhysicalAddress(image));
      set(static_cast<uint32_t>(Register::RB_COPY_DEST_PITCH), kSide | (kSide << 16));
      set(static_cast<uint32_t>(Register::RB_COPY_DEST_INFO), uint32_t(TextureFormat::k_8_8_8_8) << 7);
      reg::RB_COPY_CONTROL clear{}; clear.copy_command = CopyCommand(1);
      clear.color_clear_enable = 1;
      set(static_cast<uint32_t>(Register::RB_COLOR_CLEAR), 0); set(static_cast<uint32_t>(Register::RB_COLOR_CLEAR_LO), 0);
      set(static_cast<uint32_t>(Register::RB_DEPTH_CLEAR), 0); set(static_cast<uint32_t>(Register::RB_COPY_CONTROL), clear.value);
      reg::VGT_DRAW_INITIATOR rectangle = draw; rectangle.prim_type = PrimitiveType::kRectangleList;
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), rectangle.value});
      // Separate clears avoid the ambiguous simultaneous color/depth overlap.
      clear.color_clear_enable = 0; clear.depth_clear_enable = 1;
      set(static_cast<uint32_t>(Register::RB_COPY_CONTROL), clear.value);
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), rectangle.value});
      set(static_cast<uint32_t>(Register::RB_MODECONTROL), uint32_t(EDRAMMode::kColorDepth));
      vertex_fetch(memory.GetPhysicalAddress(vertices), 12);
      set(static_cast<uint32_t>(Register::RB_COLOR_MASK), 0);
      reg::RB_DEPTHCONTROL depth{}; depth.z_enable = depth.z_write_enable = 1;
      depth.zfunc = CompareFunction::kAlways;
      set(static_cast<uint32_t>(Register::RB_DEPTHCONTROL), depth.value);
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
      // Red occupies bits 0:7, disjoint from depth in bits 8:31.
      set(static_cast<uint32_t>(Register::RB_COLOR_MASK), 1);
      depth.z_write_enable = 0; depth.zfunc = CompareFunction::kLessEqual;
      set(static_cast<uint32_t>(Register::RB_DEPTHCONTROL), depth.value);
      color[0] = .75f;
      vertex_fetch(memory.GetPhysicalAddress(decal), 12);
    }
    // RGBA8 pixels (0,0) and (1,0) hold the fan's indices (i, i+1) and (i+2, 0). Hosts without
    // fans convert them on the CPU, so the pending resolve must land in guest memory first.
    const auto resolve_indices = [&](float first, bool clear) {
      vertex_fetch(memory.GetPhysicalAddress(vertices) + 24 * 4, 12);
      const auto fill = [&](uint32_t tl, uint32_t br, std::array<float, 4> value) {
        for (unsigned c = 0; c < 4; ++c) fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + 256 * 4 + c, value[c]);
        set(static_cast<uint32_t>(Register::PA_SC_WINDOW_SCISSOR_TL), 0x80000000 | tl);
        set(static_cast<uint32_t>(Register::PA_SC_WINDOW_SCISSOR_BR), br);
        words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
      };
      if (clear) fill(0, kSide | (kSide << 16), {0, 0, 0, 0});
      if (clear && lazy && !frame) {
        // Both the stale type-2 NOP and the GPU-produced zero are harmless.
        // A fence submits the resolve. Only the indirect command fetch should
        // deliver its first word to the physical view before the CPU sees it.
        rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(targets), 0x80000000u);
        const auto commands = memory.GetPhysicalAddress(targets);
        resolve_to(commands);
        words.insert(words.end(), {Packet(PM4_MEM_WRITE, 2), memory.GetPhysicalAddress(done) + 4, 1,
                                   Packet(PM4_INDIRECT_BUFFER, 2), commands, 1});
        vertex_fetch(memory.GetPhysicalAddress(vertices) + 24 * 4, 12);
      }
      fill(0, 1 | (1 << 16), {first / 255, 0, (first + 1) / 255, 0});
      fill(1, 2 | (1 << 16), {(first + 2) / 255, 0, 0, 0});
      set(static_cast<uint32_t>(Register::PA_SC_WINDOW_SCISSOR_TL), 0x80000000);
      set(static_cast<uint32_t>(Register::PA_SC_WINDOW_SCISSOR_BR), kSide | (kSide << 16));
      resolve_to(memory.GetPhysicalAddress(indices));
      vertex_fetch(memory.GetPhysicalAddress(vertices), 24);
    };
    if (resolved_indices) {
      resolve_indices(0, true);
      color = {.25f, .75f, .25f, 1};
    }
    if (minmax_blend) {
      // MIN against one / MAX against zero must both yield source * alpha.
      // Seed the destination explicitly, independently of EDRAM allocation.
      for (unsigned c = 0; c < 4; ++c)
        fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + 256 * 4 + c, frame & 1 ? 1.0f : 0.0f);
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
      if ((frame % 4) < 2) {
        blend.color_srcblend = blend.alpha_srcblend = BlendFactor::kSrcAlpha;
        blend.color_destblend = blend.alpha_destblend = BlendFactor::kOne;
        blend.color_comb_fcn = blend.alpha_comb_fcn = frame & 1 ? BlendOp::kMin : BlendOp::kMax;
      }
      set(static_cast<uint32_t>(Register::RB_BLENDCONTROL0), blend.value);
    }
    for (unsigned c = 0; c < 4; ++c) fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + 256 * 4 + c, color[c]);
    // ZPD around the draw: BEGIN, END with the big-endian pending token.
    const uint32_t report = memory.GetPhysicalAddress(reports) + (frame % 32) * 64;
    auto* end = memory.TranslatePhysical<uint32_t*>(report + 32);
    std::memset(end, 0, 32); end[4] = 0xEDFEFFFF;
    if (sample_counts) {
      set(static_cast<uint32_t>(Register::RB_SAMPLE_COUNT_ADDR), report);
      words.insert(words.end(), {Packet(PM4_EVENT_WRITE_ZPD, 1), ZPASS_DONE});
    }
    if (resolved_indices) {
      reg::VGT_DRAW_INITIATOR fan = draw; fan.prim_type = PrimitiveType::kTriangleFan;
      fan.source_select = SourceSelect::kDMA; fan.index_size = IndexFormat::kInt16;
      // VGT_DMA_SIZE: 3 indices, no swap.
      const auto draw_fan = [&] {
        words.insert(words.end(), {Packet(PM4_DRAW_INDX, 4), 0, fan.value, memory.GetPhysicalAddress(indices), 3});
      };
      draw_fan();
      // The upper half's indices replace them within the frame: the first draw's converted
      // copy must not be reused, nor the previous frame's for the first draw.
      resolve_indices(3, false);
      for (unsigned c = 0; c < 4; ++c) fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + 256 * 4 + c, color[c]);
      draw_fan();
    } else {
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
    }
    if (depth_alias) {
      // A second read must still see the seeded depth after the color alias write.
      vertex_fetch(memory.GetPhysicalAddress(vertices), 12);
      reg::RB_DEPTHCONTROL depth{}; depth.z_enable = 1; depth.zfunc = CompareFunction::kGreater;
      set(static_cast<uint32_t>(Register::RB_DEPTHCONTROL), depth.value);
      fp(static_cast<uint32_t>(Register::SHADER_CONSTANT_000_X) + 256 * 4, 1);
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
    }
    if (sample_counts) {
      set(static_cast<uint32_t>(Register::RB_SAMPLE_COUNT_ADDR), report + 32);
      words.insert(words.end(), {Packet(PM4_EVENT_WRITE_ZPD, 1), ZPASS_DONE});
    }
    // Resolve EDRAM (no clear) to the guest scanout image.
    vertex_fetch(memory.GetPhysicalAddress(rect), 6);
    set(static_cast<uint32_t>(Register::RB_MODECONTROL), uint32_t(EDRAMMode::kCopy));
    set(static_cast<uint32_t>(Register::RB_COPY_DEST_BASE), memory.GetPhysicalAddress(image));
    set(static_cast<uint32_t>(Register::RB_COPY_DEST_PITCH), kSide | (kSide << 16));
    set(static_cast<uint32_t>(Register::RB_COPY_DEST_INFO), uint32_t(TextureFormat::k_8_8_8_8) << 7);
    reg::RB_COPY_CONTROL copy{}; copy.copy_command = CopyCommand(1);
    copy.color_clear_enable = clear_after_resolve;
    set(static_cast<uint32_t>(Register::RB_COLOR_CLEAR), 0);
    set(static_cast<uint32_t>(Register::RB_COLOR_CLEAR_LO), 0);
    set(static_cast<uint32_t>(Register::RB_COPY_CONTROL), copy.value);
    reg::VGT_DRAW_INITIATOR rect_draw = draw; rect_draw.prim_type = PrimitiveType::kRectangleList;
    words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), rect_draw.value});
    // A visibility-tested draw after the resolve, while its result is still
    // unpublished: the renderer reads sample counters before and after it.
    set(static_cast<uint32_t>(Register::RB_MODECONTROL), uint32_t(EDRAMMode::kColorDepth));
    vertex_fetch(memory.GetPhysicalAddress(vertices), 12);
    if (sample_counts) {
      words.insert(words.end(), {Packet(PM4_VIZ_QUERY, 1), 5});
      reg::PA_SC_VIZ_QUERY viz{}; viz.viz_query_ena = 1; viz.viz_query_id = 5;
      set(static_cast<uint32_t>(Register::PA_SC_VIZ_QUERY), viz.value);
      words.insert(words.end(), {Packet(PM4_DRAW_INDX_2, 1), draw.value});
      set(static_cast<uint32_t>(Register::PA_SC_VIZ_QUERY), 0);
      words.insert(words.end(), {Packet(PM4_VIZ_QUERY, 1), 0x100u | 5});
    }
    TextureFetch fetch{}; fetch.type = FetchConstantType::kTexture;
    fetch.dimension = DataDimension::k2DOrStacked; fetch.format = TextureFormat::k_8_8_8_8;
    fetch.base_address = memory.GetPhysicalAddress(image) >> 12; fetch.pitch = kSide / 32;
    fetch.size_2d.width = kSide - 1; fetch.size_2d.height = kSide - 1; fetch.swizzle = 0x688; fetch.tiled = true;
    for (unsigned i = 0; i < 6; ++i) set(static_cast<uint32_t>(Register::SHADER_CONSTANT_FETCH_00_0) + i, reinterpret_cast<const uint32_t*>(&fetch)[i]);
    words.insert(words.end(), {Packet(PM4_XE_SWAP, 4), kSwapSignature, memory.GetPhysicalAddress(image), kSide, kSide,
        Packet(PM4_MEM_WRITE, 2), memory.GetPhysicalAddress(done), frame + 1});
    if ((write + words.size()) * 4 >= (2u << 20)) {
      // Restart the ring after the previous frame completed (it is idle).
      gpu.InitializeRingBuffer(memory.GetPhysicalAddress(ring), 19);
      write = 0;
    }
    Require(words.size() * 4 < (2u << 20), "frame probe ring capacity");
    for (size_t i = 0; i < words.size(); ++i)
      rex::memory::store_and_swap<uint32_t>(memory.TranslateVirtual(ring + uint32_t((write + i) * 4)), words[i]);
    write += uint32_t(words.size());
    gpu.WriteRegister(static_cast<uint32_t>(Register::CP_RB_WPTR), write);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (*marker != frame + 1 && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    Require(*marker == frame + 1, "frame probe completion timeout");
    if (resolved_indices && lazy && !frame)
      Require(*memory.TranslatePhysical<uint32_t*>(memory.GetPhysicalAddress(targets)) == 0,
              "indirect PM4 header was fetched from stale physical memory");
    if (lazy_access) {
      join_reader.Reset();
      const uint32_t bytes = kSide * kSide * 4;
      for (auto* view : image_views) {
        size_t length = 0; rex::memory::PageAccess access{};
        Require(rex::memory::QueryProtect(view, length, access), "query image view");
        // Published by the guest sync: still on the GPU with lazy resolve, in guest memory otherwise.
        Require((access == rex::memory::PageAccess::kNoAccess) == lazy, "image watch state after the guest sync");
      }
      // Negative control: the unwatched physical view holds what CPU reads would see without delivery.
      std::vector<uint8_t> undelivered(bytes);
      std::memcpy(undelivered.data(), memory.TranslatePhysical<uint8_t*>(memory.GetPhysicalAddress(image)), bytes);
      // A partial CPU write after the GPU result lands over it: its fault delivers the result first.
      const uint32_t pattern = 0xA5000000u | frame;
      if (frame % 3 == 1) {
        std::memcpy(image_views.back() + 28, &pattern, 4);
        std::memcpy(undelivered.data() + 28, &pattern, 4);
      }
      std::vector<std::vector<uint8_t>> seen(4, std::vector<uint8_t>(bytes));
      {
        std::vector<std::thread> readers;
        for (size_t t = 0; t < seen.size(); ++t)
          readers.emplace_back([&, t] { std::memcpy(seen[t].data(), image_views[t % image_views.size()], bytes); });
        for (auto& reader : readers) reader.join();
      }
      for (const auto& copy : seen) Require(copy == seen[0], "views of the published image disagree");
      uint32_t landed; std::memcpy(&landed, seen[0].data() + 28, 4);
      Require(frame % 3 != 1 || landed == pattern, "CPU write after the GPU result was lost");
      // Every frame's image differs from the previous one, so stale bytes are detectable.
      Require((undelivered != seen[0]) == lazy, "only lazy resolve may leave the result out of guest memory until a CPU access");
    }
    if (depth_alias) {
      for (unsigned y = 0; y < kSide; ++y) for (unsigned x = 0; x < kSide; ++x) {
        const auto offset = GetTiledOffset2D(x, y, kSide, 2);
        uint32_t pixel;
        std::memcpy(&pixel, memory.TranslateVirtual(image + uint32_t(offset)), sizeof(pixel));
        // Depth swaps 40-sample half-tiles. At 4x this is 20 guest pixels;
        // paired pixels inside the rectangle contain the seeded 0.25 depth.
        const bool msaa4 = frame % 7 == 3 || frame % 7 == 5;
        const uint32_t expected = ((frame & 1) ? 0xBF : 0) |
            (msaa4 && (x < 12 || x >= 20) ? 0x40000000 : 0);
        if (pixel != expected) std::cerr << "aliased depth pixel " << x << ',' << y << " got=" << std::hex << pixel << " expected=" << expected << std::dec << '\n';
        Require(pixel == expected, "read-only depth must test disjoint color writes and preserve depth bits");
      }
    }
    if (resolved_indices) {
      for (const bool lower : {true, false}) {
        const auto offset = GetTiledOffset2D(lower ? 4 : 24, lower ? 24 : 4, kSide, 2);
        uint32_t pixel;
        std::memcpy(&pixel, memory.TranslateVirtual(image + uint32_t(offset)), sizeof(pixel));
        if (pixel != 0xFF40BF40) std::cerr << "resolved index frame " << frame << " pixel " << (lower ? "lower" : "upper") << " got=" << std::hex << pixel << std::dec << '\n';
        Require(pixel == 0xFF40BF40, "a triangle fan must read the indices resolved before it");
      }
    }
    if (depth_bias) {
      const auto offset = GetTiledOffset2D(frame < 2 ? 2 : 24, frame < 2 ? 24 : 16, kSide, 2);
      uint32_t pixel;
      std::memcpy(&pixel, memory.TranslateVirtual(image + uint32_t(offset)), sizeof(pixel));
      if (pixel != 0xFF4040BF) std::cerr << "depth bias pixel got=" << std::hex << pixel << std::dec << '\n';
      Require(pixel == 0xFF4040BF, "shader polygon offset must preserve coplanar decal depth");
    }
    if (minmax_blend) {
      const uint32_t x = frame < 2 ? 2 : 24, y = frame < 2 ? 24 : 16;
      const auto offset = GetTiledOffset2D(x, y, kSide, 2);
      uint32_t pixel;
      std::memcpy(&pixel, memory.TranslateVirtual(image + uint32_t(offset)), sizeof(pixel));
      const uint32_t expected = (frame % 4) >= 2 ? 0x404040BF : 0x40204060;
      if (pixel != expected) std::cerr << "MIN/MAX pixel got=" << std::hex << pixel << std::dec << '\n';
      Require(pixel == expected, "MIN/MAX source factors and blend reset must match guest pixels");
    }
    if (clear_after_resolve && !sample_counts) {
      const auto offset = GetTiledOffset2D(2, 24, kSide, 2);
      uint32_t pixel;
      std::memcpy(&pixel, memory.TranslateVirtual(image + uint32_t(offset)), sizeof(pixel));
      Require(frame < 2 ? pixel != 0 : pixel == 0,
              "resolve clear must erase the old triangle before later undrawn pixels are copied");
    }
    const auto hash = x360n::native::capture::HashBytes(memory.TranslateVirtual(image), kSide * kSide * 4);
    std::cout << "frame " << frame << " scanout " << std::hex << hash[0] << hash[1] << std::dec << '\n';
    if (pipeline_cache) std::cout << "pipeline frame " << frame << " us=" <<
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - frame_start).count() << '\n';
  }
  if (lazy_access) {
    const auto hash = x360n::native::capture::HashBytes(target_views[0], extra_resolves * kSide * kSide * 4);
    std::cout << "targets " << std::hex << hash[0] << hash[1] << std::dec << '\n';
  }
}
}
X360N_PROBE_MAIN {
  try {
    // Test helper: shorten a file (damaged capture control).
    if (argc == 4 && std::filesystem::path(argv[1]).string() == "--truncate") {
      std::filesystem::resize_file(argv[2], std::stoull(std::filesystem::path(argv[3]).string()));
      return 0;
    }
    Require(argc >= 4, "usage: x360n_native_frame_probe OUTPUT d3d12|vulkan FRAMES [--draws N --resolves K] [--no-sample-counts] [cvar=value...]");
    const ProbeArg api = argv[2];
    Require(api == X360N_PROBE_ARG("d3d12") || api == X360N_PROBE_ARG("vulkan"), "invalid graphics API");
    const uint32_t frames = uint32_t(std::stoul(std::filesystem::path(argv[3]).string()));
    Require(frames >= 1 && frames <= 2000, "frames must be in [1, 2000]");
    const std::filesystem::path output(argv[1]); std::filesystem::create_directories(output);
    const bool xenos = argc >= 5 && ProbeArg(argv[4]) == X360N_PROBE_ARG("--xenos");
    uint32_t extra_draws = 0, extra_resolves = 0, edram_base = 0;
    bool sample_counts = true, clear_after_resolve = false, pipeline_cache = false, minmax_blend = false, vertex_aliases = false, depth_bias = false, depth_unorm = false, color64 = false, depth_alias = false, resolved_indices = false, lazy_access = false;
    int first_cvar = xenos ? 5 : 4;
    while (first_cvar < argc) {
      const auto flag = std::filesystem::path(argv[first_cvar]).string();
      if (flag == "--no-sample-counts") { sample_counts = false; ++first_cvar; continue; }
      if (flag == "--clear-after-resolve") { clear_after_resolve = true; ++first_cvar; continue; }
      if (flag == "--pipeline-cache") { pipeline_cache = true; ++first_cvar; continue; }
      if (flag == "--minmax-blend") { minmax_blend = true; ++first_cvar; continue; }
      if (flag == "--vertex-aliases") { vertex_aliases = true; ++first_cvar; continue; }
      if (flag == "--depth-bias") { depth_bias = true; sample_counts = false; ++first_cvar; continue; }
      if (flag == "--depth-bias-unorm") { depth_bias = depth_unorm = true; sample_counts = false; ++first_cvar; continue; }
      if (flag == "--depth-alias") { depth_alias = depth_unorm = true; sample_counts = false; ++first_cvar; continue; }
      if (flag == "--color64") { color64 = true; ++first_cvar; continue; }
      if (flag == "--resolved-indices") { resolved_indices = true; sample_counts = false; ++first_cvar; continue; }
      if (flag == "--lazy-access") { lazy_access = true; ++first_cvar; continue; }
      if (flag == "--edram-base" && first_cvar + 1 < argc) {
        const auto base = std::stoull(std::filesystem::path(argv[first_cvar + 1]).string());
        Require(base < 8192, "EDRAM base must fit its guest register");
        edram_base = uint32_t(base);
        first_cvar += 2; continue;
      }
      if ((flag != "--draws" && flag != "--resolves") || first_cvar + 1 >= argc) break;
      (flag == "--draws" ? extra_draws : extra_resolves) = uint32_t(std::stoul(std::filesystem::path(argv[first_cvar + 1]).string()));
      first_cvar += 2;
    }
    Require(extra_draws <= 4096 && extra_resolves <= 64 && (extra_draws == 0) == (extra_resolves == 0), "invalid --draws/--resolves");
    Require(!minmax_blend || (!pipeline_cache && !extra_draws), "MIN/MAX fixture uses its own two draws per frame");
    Require(!depth_bias || (!minmax_blend && !pipeline_cache && !vertex_aliases && !extra_draws), "depth fixture uses its own draws");
    Require(!color64 || depth_bias, "64bpp color requires the MSAA depth fixture");
    Require(!depth_alias || (xenos && !depth_bias && !minmax_blend && !pipeline_cache && !vertex_aliases && !extra_draws && !clear_after_resolve), "aliased depth fixture requires only --xenos");
    Require(!resolved_indices || (!depth_bias && !depth_alias && !minmax_blend && !pipeline_cache && !vertex_aliases && !extra_draws && !clear_after_resolve && !lazy_access), "resolved index fixture uses its own draws");
    const auto backend = api == X360N_PROBE_ARG("d3d12") ? "d3d12" : "vulkan";
    const auto selected = xenos ? std::string(backend) : "native-" + std::string(backend);
    const auto module = xenos ? "rexgpu-xenos-" + std::string(backend) : "rexgpu-native";
    x360n::GPUProbeApp app(output, module, selected);
    std::vector<std::string> options{
        "--app.user_root=" + rex::string::PathToUTF8(output / "user"),
        "--log.file_name=" + rex::string::PathToUTF8(std::filesystem::absolute(output / "runtime.log"))};
    if (pipeline_cache)
      options.emplace_back("--app.cache_root=" + rex::string::PathToUTF8(output / "pipeline-cache"));
    for (int i = first_cvar; i < argc; ++i) {
      const auto assignment = std::filesystem::path(argv[i]).string();
      Require(assignment.find('=') != std::string::npos, "invalid setting assignment");
      options.emplace_back("--" + assignment);
    }
    const auto initialized = app.Init(rex::CLIArgList::Parse(options));
    if (!initialized) throw std::runtime_error(initialized.error().GetDescription());
    auto& graphics = static_cast<rex::gpu::IGraphicsDriver&>(app.GetProbeDriver());
    auto* gpu = graphics.AsXenos();
    Require(gpu != nullptr, "frame probe requires a Xenos-family driver");
    const auto surface = graphics.SetSurface({});
    if (!surface) throw std::runtime_error(surface.error().GetDescription());
    rex::kernel::TitleRuntime runtime(rex::ppc::PPCImage{});
    const auto game = runtime.GetTitlePaths().game_root.Set(output);
    const auto entry = runtime.GetTitlePaths().entry.Set(std::string{});
    Require(bool(game) && bool(entry), "frame probe paths unavailable");
    const auto loaded = runtime.Load();
    if (!loaded) throw std::runtime_error(loaded.error().GetDescription());
    auto* memory = dynamic_cast<rex::kernel::GuestAddressSpace*>(&runtime.GetGuestHeap());
    Require(memory != nullptr, "frame probe requires the canonical address space");
    if (pipeline_cache)
      Require(xenos && extra_draws >= 32, "--pipeline-cache requires --xenos and at least 32 extra draws");
    const auto storage_start = std::chrono::steady_clock::now();
    rex::TitleInfo title;
    if (pipeline_cache) title.title_id=0x0000F00D;
    const auto attached = graphics.AttachTitle(title, runtime.GetPhysicalMemory(),
        runtime.GetPhysicalWriteWatch(), runtime.GetGuestInterrupts());
    if (!attached) throw std::runtime_error(attached.error().GetDescription());
    rex::ScopeGuard detach([&] { graphics.DetachTitle(); });
    if (pipeline_cache) {
      std::cout << "pipeline storage setup us=" << std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - storage_start).count() << '\n';
    }
    bool lazy = false;
    if (!xenos) {
      auto setting = rex::GetSettingsRegistry().Find("gpu.native.lazy_resolve");
      auto capture = rex::GetSettingsRegistry().Find("gpu.native.capture");
      Require(setting && capture, "Native writeback settings unavailable");
      lazy = (*setting)->GetText() == "true" && (*capture)->GetText().empty();
    }
    Run(*gpu, *memory, frames, extra_draws, extra_resolves, sample_counts, edram_base, clear_after_resolve, pipeline_cache, minmax_blend, vertex_aliases, depth_bias, depth_unorm, color64, depth_alias, resolved_indices, lazy_access, lazy);
    detach.Reset();
    runtime.Unload(rex::kernel::TitleUnloadReason::kAppStop);
    app.Shutdown();
    std::cout << "PASS frames=" << frames << '\n';
    return 0;
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
