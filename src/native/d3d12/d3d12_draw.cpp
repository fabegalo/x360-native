#include "../quality/settings.h"
#include "d3d12_render.h"
#include "d3d12_hybrid.h"
#include "d3d12_tessellation.h"
#include "../shaders/rectangle_shader.h"
#include "../shaders/point_shader.h"
#include "../textures/texture_load.h"
#include "../commands/primitive_indices.h"
#include <gpu/xenos/pipeline/render_target/cache.h>
#include <rex/logging/log_category.h>
#include <rex/xenos/texture.h>
#include <cmath>
#include <bit>
#include <d3dcompiler.h>
#include <gpu/xenos/xenos_settings.h>
#include <fstream>
#include <stdexcept>
#include "../../supervisor/fs_io.h"



namespace x360n::native {
namespace draw_util = rex::gpu::draw_state;
using namespace rex::gpu;
using rex::xenos::RegisterFile;
namespace xenos = rex::xenos;
using namespace rex::xenos;
using T = DXBCShaderTranslator;
namespace {
void Require(bool v, const char* what) { if (!v) throw std::runtime_error(std::string("Native draw: ") + what); }
uint64_t CpuNs(bool process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (process) GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
  else GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
  auto ticks = [](FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
  return (ticks(kernel) + ticks(user)) * 100;
}
}
const std::vector<uint8_t>& D3D12Render::RectangleShader(unsigned interpolators, unsigned clip_planes) {
  auto& binary = rectangles_[interpolators | (clip_planes << 8)];
  if (!binary.empty()) return binary;
  binary = CompileRectangleShader(interpolators, clip_planes);
  return binary;
}

D3D12Render::Ptr<ID3D12PipelineState> D3D12Render::CreatePipeline(D3D12_GRAPHICS_PIPELINE_STATE_DESC pd,
    uint64_t vs_hash, uint64_t ps_hash, rex::gpu::ShaderModificationKey vm, rex::gpu::ShaderModificationKey pm, uint32_t primitive, uint32_t msaa,
    unsigned planes, uint32_t mask, size_t id) {
  // Runs on a pipeline worker (or inline with native_pipeline_threads=0).
  // Uses only immutable renderer state, the thread-safe device and atomics.
  auto disk = pipeline_store_.Load(pd);
  const auto start = stats_enabled_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  const auto thread_start = stats_enabled_ ? CpuNs(false) : 0;
  if (stats_enabled_) REXLOG_INFO("Native PSO begin id={} VS={:016X} PS={:016X} vm={:016X} pm={:016X} primitive={} msaa={}",
      id, vs_hash, ps_hash, vm, pm, primitive, msaa);
  Ptr<ID3D12PipelineState> pipeline;
  pd.CachedPSO = {disk.blob.data(), disk.blob.size()};
  auto hr = device_->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pipeline));
  if (!disk.blob.empty()) {
    if (SUCCEEDED(hr)) ++pipeline_disk_hits_;
    else {
      ++pipeline_disk_rejects_; pipeline.Reset(); pd.CachedPSO = {};
      // Opaque blobs may become invalid after a driver or adapter change.
      hr = device_->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pipeline));
    }
  }
  if (SUCCEEDED(hr) && (disk.blob.empty() || !pd.CachedPSO.CachedBlobSizeInBytes)) pipeline_store_.Save(disk, pipeline.Get());
  if (stats_enabled_) {
    auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    auto thread = CpuNs(false) - thread_start;
    pipeline_ns_async_ += wall; pipeline_thread_ns_async_ += thread; ++pipeline_creations_;
    REXLOG_INFO("Native PSO end id={} wall_ms={} thread_cpu_ms={} HRESULT={:08X}",
        id, wall / 1000000, thread / 1000000, uint32_t(hr));
  }
  if (FAILED(hr)) {
    REXLOG_ERROR("Native PSO HRESULT={:08X} VS={:016X} PS={:016X} primitive={} MSAA={} clip={} interpolators={:X}",
        uint32_t(hr), vs_hash, ps_hash, primitive, msaa, planes, mask);
    if (!settings_.dump_shaders.Get().empty()) {
      const char* names[]{"failed-vs", "failed-ps", "failed-gs"};
      D3D12_SHADER_BYTECODE stages[]{pd.VS, pd.PS, pd.GS};
      for (unsigned i = 0; i < 3; ++i) if (stages[i].BytecodeLength) {
        auto path = std::filesystem::path(settings_.dump_shaders.Get()) / names[i];
        x360n::io::ofstream binary(path.string() + ".dxbc", std::ios::binary);
        binary.write(static_cast<const char*>(stages[i].pShaderBytecode), stages[i].BytecodeLength);
        Ptr<ID3DBlob> disassembly;
        if (SUCCEEDED(D3DDisassemble(stages[i].pShaderBytecode, stages[i].BytecodeLength, 0, nullptr, &disassembly))) {
          x360n::io::ofstream text(path.string() + ".txt");
          text.write(static_cast<const char*>(disassembly->GetBufferPointer()), disassembly->GetBufferSize());
        }
      }
    }
    throw std::runtime_error("Native draw: graphics pipeline creation failed HRESULT=" + std::to_string(uint32_t(hr)));
  }
  return pipeline;
}

void D3D12Render::Draw(const RegisterFile& r, rex::IPhysicalMemory& memory, Shader* vertex, Shader* pixel,
    PrimitiveType primitive, uint32_t count, const DrawIndices* indices, DrawPurpose purpose) {
  SubmitEarly();
  ++recorded_work_;
  Timer timer(stats_enabled_, draw_ns_);
  auto phase_start = stats_enabled_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  auto finish_phase = [&](uint64_t& elapsed) {
    if (!stats_enabled_) return;
    const auto now = std::chrono::steady_clock::now();
    elapsed += std::chrono::duration_cast<std::chrono::nanoseconds>(now - phase_start).count();
    phase_start = now;
  };
  Require(vertex, "missing vertex shader");
  auto& vs = *static_cast<DXBCShader*>(vertex);
  auto* ps = static_cast<DXBCShader*>(pixel);
  static bool draw_dumped = false;
  static const auto dump_dir = GetNativeSettings().draw_dump.Get();
  static const uint64_t dump_hash = GetNativeSettings().draw_dump_ps.Get().empty() ? 0 :
      std::stoull(GetNativeSettings().draw_dump_ps.Get(), nullptr, 16);
  if (!dump_dir.empty() && !draw_dumped && ps && ps->GetUcodeDataHash() == dump_hash) {
    Flush(kFlushDrain);
    const auto dir = std::filesystem::path(dump_dir);
    x360n::io::create_directories(dir);
    auto save = [&](const std::string& name, const void* p, size_t n) {
      x360n::io::ofstream(dir / name, std::ios::binary).write(static_cast<const char*>(p), n);
    };
    save("registers.bin", r.values, sizeof(r.values));
    save("vs.bin", vs.GetUcodeDwords(), vs.GetUcodeDwordCount() * 4);
    save("ps.bin", ps->GetUcodeDwords(), ps->GetUcodeDwordCount() * 4);
    x360n::io::ofstream(dir / "draw.txt") << uint32_t(primitive) << ' ' << count << ' ' << bool(indices);
    if (indices) save("indices.bin", indices, sizeof(*indices));
    auto range = [&](uint32_t address, uint32_t bytes) {
      if (address && bytes && uint64_t(address) + bytes <= 0x20000000)
        save("memory-" + std::to_string(address) + ".bin", memory.GetReadOnlyPhysicalSpan({address, bytes}).value().data(), bytes);
    };
    if (indices) range(indices->guest_base, indices->length);
    for (uint32_t fetch_constant = 0; fetch_constant < 96; ++fetch_constant) {
    if (!((vs.GetConstantRegisterMap().vertex_fetch_bitmap[fetch_constant / 32] |
          (ps ? ps->GetConstantRegisterMap().vertex_fetch_bitmap[fetch_constant / 32] : 0u)) &
          (uint32_t(1) << (fetch_constant % 32)))) continue;
      auto f = r.GetVertexFetch(fetch_constant);
      f.address &= 0x07FFFFFF;
      if (f.type == FetchConstantType::kVertex) range(f.address << 2, f.size << 2);
    }
    for (unsigned i = 0; i < 32; ++i) {
      auto f = r.GetTextureFetch(i);
      if (!TextureFetchSampled(f, settings_.allow_invalid_fetch_constants.Get())) continue;
      uint32_t w, h, d, base, mip, lo, hi;
      rex::xenos::GetSubresourcesFromFetchConstant(f, &w, &h, &d, &base, &mip, &lo, &hi);
      uint32_t guest_pitch = f.pitch;
      if (f.dimension == DataDimension::k1D) rex::xenos::RemapWide1DTexture(w, h, guest_pitch, hi);
      auto layout = rex::xenos::GetGuestTextureLayout(f.dimension, guest_pitch, w + 1, h + 1, d + 1, f.tiled, f.format, f.packed_mips, true, hi);
      range(base << 12, layout.base.level_data_extent_bytes);
      if (hi) range(mip << 12, layout.mips_total_extent_bytes);
    }
    draw_dumped = true;
    REXLOG_INFO("Native isolated draw captured to {}", dir.string());
  }
  if (r.Get<reg::RB_MODECONTROL>().edram_mode == EDRAMMode::kDepthOnly) ps = nullptr;
  const bool polygon = draw_util::IsPrimitivePolygonal(r);
  const auto face_mode = r.Get<reg::PA_SU_SC_MODE_CNTL>();
  if (polygon && face_mode.poly_mode == PolygonModeEnable::kDualMode &&
      face_mode.polymode_front_ptype != face_mode.polymode_back_ptype &&
      !face_mode.cull_front && !face_mode.cull_back && draw_util::IsRasterizationPotentiallyDone(r, polygon)) {
    // One host fill mode per pipeline. Both passes retain the original winding;
    // only the first executes guest vertex memory exports.
    auto pass = std::make_unique<RegisterFile>(r);
    auto mode = face_mode; mode.cull_back = 1; mode.polymode_back_ptype = mode.polymode_front_ptype;
    (*pass)[reg::PA_SU_SC_MODE_CNTL::kRegisterIndex] = mode.value;
    Draw(*pass, memory, vertex, pixel, primitive, count, indices, purpose);
    mode = face_mode; mode.cull_front = 1; mode.polymode_front_ptype = mode.polymode_back_ptype;
    (*pass)[reg::PA_SU_SC_MODE_CNTL::kRegisterIndex] = mode.value;
    const auto second_purpose = purpose == DrawPurpose::kGuest || purpose == DrawPurpose::kGuestWithoutVertexExports
        ? DrawPurpose::kGuestWithoutVertexExports : DrawPurpose::kVisibility;
    Draw(*pass, memory, vertex, pixel, primitive, count, indices, second_purpose);
    return;
  }
  const auto fill = polygon && face_mode.poly_mode == PolygonModeEnable::kDualMode
      ? (face_mode.cull_front ? face_mode.polymode_back_ptype : face_mode.polymode_front_ptype)
      : PolygonType::kTriangles;

  const bool rasterization = draw_util::IsRasterizationPotentiallyDone(r, polygon);
  if (!count || (!rasterization && !(purpose != DrawPurpose::kVisibility && purpose != DrawPurpose::kGuestWithoutVertexExports && vs.GetMemExportEMWritten()))) return;
  if (!rasterization) ps = nullptr;
  const bool vertex_export = purpose != DrawPurpose::kVisibility && purpose != DrawPurpose::kGuestWithoutVertexExports && vs.GetMemExportEMWritten();
  const bool memexport = vertex_export || (ps && ps->GetMemExportEMWritten());
  std::vector<MemExportRange> memexport_ranges;
  if (memexport) {
    for (auto* shader : {&vs, ps}) if (shader && shader->GetMemExportEMWritten() && (shader != &vs || vertex_export)) {
      auto [entry, inserted] = memexport_addresses_known_.try_emplace(shader, false);
      if (inserted) entry->second = MemExportAddressesKnown(*shader);
      AddMemExportRanges(r, *shader, entry->second, memexport_ranges);
    }
    MergeMemExportRanges(memexport_ranges);
  }
  const auto tess = GetTessellation(r, primitive);
  const auto msaa = rasterization ? r.Get<reg::RB_SURFACE_INFO>().msaa_samples : MSAASamples::k1X;
  Require(msaa <= MSAASamples::k4X, "invalid MSAA sample count");
  const bool point = rasterization && primitive == PrimitiveType::kPointList;
  const bool line = rasterization && IsLinePrimitive(primitive);
  const bool convert = rasterization && !tess && NeedsPrimitiveConversion(primitive);
  const uint32_t index_bytes = indices && indices->format == IndexFormat::kInt16 ? 2 : 4;
  if (indices) {
    Require(uint64_t(indices->count) * index_bytes <= indices->length, "index count outside buffer");
    Require(uint64_t(indices->guest_base) + indices->length <= 0x20000000 && count <= indices->count,
        "index physical extent invalid");
  }
  // The guest shader already swaps SV_VertexID before applying the original
  // index offset and clamp. Read ordinary indices directly from the resident
  // mirror, as Xenos does, without CPU normalization or another upload. R16
  // zero-extension followed by 8-in-16 swaps only its low two bytes. The other
  // R16 endian modes swap adjacent indices as well and stay on the CPU path.
  // R16's maximum restart marker is also D3D12's fixed strip cut, unchanged
  // by the accepted endian modes. Other restart values retain normalization.
  // MEMEXPORT also stays there: a UAV cannot simultaneously be an IA buffer.
  const bool index_restart = face_mode.multi_prim_ib_ena &&
      (primitive == PrimitiveType::kTriangleStrip || primitive == PrimitiveType::k2DTriStrip);
  const bool fixed_strip_cut = index_restart && indices && FixedStripCut(indices->format, indices->endianness,
      r.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx);
  const bool gpu_indices = indices && !tess && !convert && !memexport && (!index_restart || fixed_strip_cut) &&
      !(indices->guest_base & (index_bytes - 1)) &&
      (index_bytes == 4 || indices->endianness == Endian::kNone || indices->endianness == Endian::k8in16);
  std::optional<HybridColorKey> hybrid_key;
  if (hybrid_color_ && ps && !memexport && !tess && !visibility_only_ &&
      fill == PolygonType::kTriangles && r.Get<reg::RB_MODECONTROL>().edram_mode == EDRAMMode::kColorDepth &&
      (purpose == DrawPurpose::kGuest || purpose == DrawPurpose::kGuestWithoutVertexExports) &&
      (primitive == PrimitiveType::kTriangleList || primitive == PrimitiveType::kTriangleStrip || primitive == PrimitiveType::k2DTriStrip))
    hybrid_key = hybrid_color_->Classify(r, draw_util::GetNormalizedColorMask(r, ps->GetWritesColorTargets()));
  if (!hybrid_key) EndHybridColor();
  if (rasterization && !tess && primitive != PrimitiveType::kTriangleList && primitive != PrimitiveType::kTriangleStrip &&
      primitive != PrimitiveType::kRectangleList && !convert && !line && !point && primitive != PrimitiveType::k2DTriStrip)
    throw std::runtime_error("Native draw: primitive conversion not implemented (primitive=" +
        std::to_string(uint32_t(primitive)) + ", count=" + std::to_string(count) + ")");
  if (view_count_ > 60000 || sampler_count_ > 1700 || transient_.size() > 5000) Flush(kFlushCapacity);
  auto program = r.Get<reg::SQ_PROGRAM_CNTL>();
  uint32_t param = kMaxInterpolators;
  auto mask = ps ? vs.GetWritesInterpolators() & ps->GetInterpolatorInputMask(program, r.Get<reg::SQ_CONTEXT_MISC>(), param) : 0;
  T::Modification vm(shaders.translator.GetDefaultVertexShaderModification(vs.GetDynamicAddressableRegisterCount(program.vs_num_reg), tess ? tess.host : Shader::HostVertexShaderType::kVertex));
  T::Modification pm(shaders.translator.GetDefaultPixelShaderModification(ps ? ps->GetDynamicAddressableRegisterCount(program.ps_num_reg) : 0));
  if (vertex_export && !memexport_addresses_known_.at(&vs)) vm.value |= T::Modification::kMemExportDynamicAddress;
  if (ps && ps->GetMemExportEMWritten() && !memexport_addresses_known_.at(ps)) pm.value |= T::Modification::kMemExportDynamicAddress;
  if ((purpose == DrawPurpose::kVisibility || purpose == DrawPurpose::kGuestWithoutVertexExports)) vm.value |= T::Modification::kMemExportDisabled;
  pm.pixel.rov_sample_counts = sample_counting_;
  if(striped_counts_ && sample_counting_ && !visibility_only_) pm.value |= T::Modification::kNativeStripedSampleCounts;
  if (hybrid_key) pm.value |= T::Modification::kNativeHardwareColor;
  else if (rov_specialization_ && ps) {
    // Drop the run-time tests of state fixed by the draw. alpha_2bit stays off:
    // it selects another blend result, not a smaller shader for the same one.
    const auto state = draw_util::GetInterlockPixelShaderSpecialization(r, draw_util::GetNormalizedDepthControl(r),
        draw_util::GetNormalizedColorMask(r, ps->GetWritesColorTargets()));
    pm.pixel.rov_depth_stencil_disabled = state.depth_stencil_disabled;
    pm.SetROVMSAASamples(msaa);
    for (unsigned i = 0; i < T::Modification::kROVColorFormatRenderTargets; ++i)
      if (state.color_formats[i]) pm.SetROVColorFormat(i, *state.color_formats[i]);
    pm.pixel.rov_no_blend = state.no_blend;
  }
  if (r.Get<reg::PA_SU_SC_MODE_CNTL>().persp_corr_dis) pm.value |= T::Modification::kInterpolatorNoPerspective;
  vm.vertex.interpolator_mask = pm.pixel.interpolator_mask = mask;
  pm.pixel.interpolators_centroid = mask & ~GetInterpolatorSamplingPattern(msaa, r.Get<reg::SQ_CONTEXT_MISC>().sc_sample_cntl, r.Get<reg::SQ_INTERPOLATOR_CNTL>().sampling_pattern);
  auto clip = r.Get<reg::PA_CL_CLIP_CNTL>();
  unsigned planes = !rasterization || clip.clip_disable ? 0 : clip.ucp_ena;
  vm.vertex.user_clip_plane_count = std::popcount(planes);
  vm.vertex.user_clip_plane_cull = planes && clip.ucp_cull_only_ena;
  vm.vertex.vertex_kill_and = (vs.GetWritesPointSizeEdgeFlagKillVertex() & 4) && !clip.vtx_kill_or;
  if (point || fill == PolygonType::kPoints) vm.vertex.output_point_size = (vs.GetWritesPointSizeEdgeFlagKillVertex() & 1) != 0;
  if (point) {
    vm.vertex.point_ps_ucp_mode = clip.ps_ucp_mode;
    vm.vertex.output_point_size = (vs.GetWritesPointSizeEdgeFlagKillVertex() & 1) != 0;
    vm.vertex.vertex_kill_and = (vs.GetWritesPointSizeEdgeFlagKillVertex() & 4) && !clip.vtx_kill_or;
    pm.pixel.param_gen_point = param < kMaxInterpolators;
  }
  if (param < kMaxInterpolators) { pm.pixel.param_gen_enable = 1; pm.pixel.param_gen_interpolator = param; }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = tess ? root_tess_.Get() : root_.Get();
  if (gpu_indices && fixed_strip_cut) pd.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
  {
  Timer shader_timer(stats_enabled_, shader_ns_);
  auto* vt = shaders.Translate(vs, vm.value);
  pd.VS = {vt->GetTranslatedBinary().data(), vt->GetTranslatedBinary().size()};
  if (ps) { auto* pt = shaders.Translate(*ps, pm.value); pd.PS = {pt->GetTranslatedBinary().data(), pt->GetTranslatedBinary().size()}; }
  else if (rasterization) { auto& depth_shader = depth_shaders_[visibility_only_ ? 2 : sample_counting_]; if (depth_shader.empty()) depth_shader = shaders.translator.CreateDepthOnlyPixelShader(sample_counting_, visibility_only_, striped_counts_); pd.PS = {depth_shader.data(), depth_shader.size()}; }
  if (point || (rasterization && primitive == PrimitiveType::kRectangleList)) {
    GeometryShaderKey key;
    key.type = point ? PipelineGeometryShader::kPointList : PipelineGeometryShader::kRectangleList;
    key.interpolator_count = std::popcount(mask);
    key.user_clip_plane_count = vm.vertex.user_clip_plane_count;
    key.user_clip_plane_cull = vm.vertex.user_clip_plane_cull;
    key.has_vertex_kill_and = vm.vertex.vertex_kill_and;
    key.has_point_size = vm.vertex.output_point_size;
    key.has_point_coordinates = pm.pixel.param_gen_point;
    key.point_ps_ucp_mode = vm.vertex.point_ps_ucp_mode;
    auto& gs = points_[key.key];
    if (gs.empty()) CreateDxbcGeometryShader(key, gs);
    pd.GS = {gs.data(), gs.size() * sizeof(uint32_t)};
  }
  }
  if (rasterization && fill == PolygonType::kPoints) {
    const unsigned clip_count = vm.vertex.user_clip_plane_cull ? 0 : vm.vertex.user_clip_plane_count;
    const unsigned cull_count = (vm.vertex.user_clip_plane_cull ? vm.vertex.user_clip_plane_count : 0) + vm.vertex.vertex_kill_and;
    const unsigned key = std::popcount(mask) | (clip_count << 5) | (cull_count << 9) | (vm.vertex.output_point_size << 13);
    auto& gs = polygon_points_[key];
    if (gs.empty()) gs = CompilePolygonPointShader(std::popcount(mask), clip_count, cull_count, vm.vertex.output_point_size);
    pd.GS = {gs.data(), gs.size()};
  }
  if (tess) SetTessellationStages(pd, tess);
  pd.SampleMask = UINT_MAX; pd.SampleDesc.Count = 1;
  if (hybrid_key) {
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pd.SampleDesc.Count = hybrid_key->msaa ? 4 : 1;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = uint8_t(draw_util::GetNormalizedColorMask(r, ps->GetWritesColorTargets()) & 15);
  }
  pd.PrimitiveTopologyType = tess ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH : !rasterization || point ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : line ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  auto mode = r.Get<reg::PA_SU_SC_MODE_CNTL>();
  // Restart is applied to CPU-normalized indices below.

  // Polygon offset is applied by the translated ROV depth test (constants below).
  pd.RasterizerState.FillMode = fill == PolygonType::kLines ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = !rasterization || !polygon ? D3D12_CULL_MODE_NONE : mode.cull_front ? D3D12_CULL_MODE_FRONT : mode.cull_back ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
  pd.RasterizerState.FrontCounterClockwise = !mode.face;
  pd.RasterizerState.DepthClipEnable = !clip.clip_disable;
  pd.RasterizerState.ForcedSampleCount = hybrid_key ? 0 : msaa == MSAASamples::k1X ? 1 : 4;
  // Pointer identity is stable in the shader cache. The zeroed descriptor also includes every pipeline state.
  PipelineKey key;
  std::memcpy(key.bytes.data(), &pd, sizeof(pd));
  if (!last_pipeline_ || !(key == last_pipeline_key_)) {
    last_pipeline_ = &pipelines_[key];
    last_pipeline_key_ = key;
  }
  auto& pipeline = *last_pipeline_;
  if (!pipeline.valid()) {
    static const auto pso_dump = GetNativeSettings().pso_dump.Get();
    if (!pso_dump.empty()) {
      const auto dir = std::filesystem::path(pso_dump);
      x360n::io::create_directories(dir);
      auto save = [&](const char* name, const void* bytes, size_t size) {
        x360n::io::ofstream out(dir / name, std::ios::binary);
        out.write(static_cast<const char*>(bytes), size);
        Require(bool(out), "PSO diagnostic write failed");
      };
      auto saved = pd; saved.pRootSignature = nullptr;
      saved.VS.pShaderBytecode = saved.PS.pShaderBytecode = saved.GS.pShaderBytecode = nullptr;
      save("pso.bin", &saved, sizeof(saved));
      save("vs.dxbc", pd.VS.pShaderBytecode, pd.VS.BytecodeLength);
      save("ps.dxbc", pd.PS.pShaderBytecode, pd.PS.BytecodeLength);
      save("gs.dxbc", pd.GS.pShaderBytecode, pd.GS.BytecodeLength);
    }
    // The description points at translations, geometry/tessellation shaders
    // and root signatures that live as long as this renderer. Creation runs
    // on a pipeline worker; the draw is recorded now and bound to the result
    // (D3D12Commands), so the render thread keeps recording while drivers
    // compile, and pipelines of one submission compile concurrently.
    pipeline = pipeline_workers_->Submit(std::function<Ptr<ID3D12PipelineState>()>(
        [this, pd, vs_hash = vs.GetUcodeDataHash(), ps_hash = ps ? ps->GetUcodeDataHash() : 0, vm = vm.value, pm = pm.value,
         primitive = uint32_t(primitive), msaa = uint32_t(msaa), planes, mask, id = pipelines_.size()] {
          return CreatePipeline(pd, vs_hash, ps_hash, vm, pm, primitive, msaa, planes, mask, id);
        }));
  }
  // Ranges this draw reads on the CPU (indices, textures converted on the
  // CPU) must hold earlier resolve results before anything is recorded (a
  // later flush would orphan state). Vertices and GPU-loaded textures read
  // the resident mirror, where resolve results already are.
  forced_filtering_mask_ = vs.GetForcedFilteringTextureMaskAfterTranslation() |
      (ps ? ps->GetForcedFilteringTextureMaskAfterTranslation() : 0);
  finish_phase(draw_prepare_ns_);
  if (!writeback_.empty() || pending_readback_batches_ || lazy_) {
    if (indices && !gpu_indices) SyncGuestRead(indices->guest_base, indices->length, kReadIndices);
    for (auto* shader : {&vs, ps}) if (shader)
      for (const auto& t : shader->GetTextureBindingsAfterTranslation()) {
        auto f = r.GetTextureFetch(t.fetch_constant);
        // Few formats are converted on the CPU: check that before the view.
        if ((!texture_cpu_ && !NeedsCpuConversion(f.format, t.is_signed, false)) ||
            !TextureViewActive(f, t.dimension, t.is_signed, settings_.allow_invalid_fetch_constants.Get(),
                               (forced_filtering_mask_ >> t.fetch_constant) & 1u)) continue;
        uint32_t wm, hm, dm, base, mip, lo, hi;
        rex::xenos::GetSubresourcesFromFetchConstant(f, &wm, &hm, &dm, &base, &mip, &lo, &hi);
        uint32_t guest_pitch = f.pitch;
        if (f.dimension == DataDimension::k1D) rex::xenos::RemapWide1DTexture(wm, hm, guest_pitch, hi);
        // Same extents BindTextures reads (all levels, conservatively).
        auto layout = rex::xenos::GetGuestTextureLayout(f.dimension, guest_pitch, wm + 1, hm + 1, dm + 1, f.tiled, f.format, f.packed_mips, true, hi);
        if (base) SyncGuestRead(base << 12, (layout.base.level_data_extent_bytes + 3u) & ~3u, kReadCpuTexture);
        if (mip && hi) SyncGuestRead(mip << 12, (layout.mips_total_extent_bytes + 3u) & ~3u, kReadCpuTexture);
      }
  }
  // CPU dependencies and capacity checks may rotate recording arenas. Reserve
  // in the final arena before recording any draw bindings or mirror uploads.
  uint64_t readback_bytes = 0;
  for (const auto& range : memexport_ranges) readback_bytes += (uint64_t(range.length) + 255) & ~uint64_t(255);
  ReserveReadback(readback_bytes);
  if (hybrid_key) hybrid_color_->Begin(*hybrid_key);
  auto& mirror = Mirror(memory);
  if (gpu_indices) mirror.RequestRange(indices->guest_base, count * index_bytes);
  for (const auto& range : memexport_ranges) mirror.RequestRange(range.address, range.length);
  // Pixel shaders can vfetch too (Canary fc87e02).
  for (uint32_t word = 0; word < 3; ++word)
  for (uint32_t used = vs.GetConstantRegisterMap().vertex_fetch_bitmap[word] |
           (ps ? ps->GetConstantRegisterMap().vertex_fetch_bitmap[word] : 0u); used; used &= used - 1) {
    const uint32_t fetch_constant = word * 32 + uint32_t(std::countr_zero(used));
    auto f = r.GetVertexFetch(fetch_constant);
    f.address &= 0x07FFFFFF;
    if (f.type == FetchConstantType::kInvalidVertex) {
      // D3D marks unset streams invalid; guest shaders may reference them
      // only under a predicate (4E1DA281CC3D7EDB: vf5 behind c127.x). The
      // translated fetch reads guest memory itself, as the guest program
      // decides; nothing exists to upload for this constant.
      if (invalid_vertex_fetches_++ < 8)
        REXLOG_WARN("Native: draw references invalid vertex fetch {} ({:08X} {:08X}), VS {:016X}; executed as programmed",
            fetch_constant, f.dword_0, f.dword_1, vs.GetUcodeDataHash());
      continue;
    }
    if (f.type != FetchConstantType::kVertex) {
      char text[160];
      std::snprintf(text, sizeof(text), "Native draw: invalid vertex fetch type %u (constant %u dwords %08X %08X, VS %016llX)",
          uint32_t(f.type), fetch_constant, f.dword_0, f.dword_1, (unsigned long long)vs.GetUcodeDataHash());
      throw std::runtime_error(text);
    }
    // Uploads only pages the CPU wrote since they were last valid.
    mirror.RequestRange(f.address << 2, f.size << 2);
  }
  D3D12_INDEX_BUFFER_VIEW ib{};
  finish_phase(draw_memory_ns_);
  std::vector<IndexRange> index_ranges;
  if (gpu_indices) {
    ib = {memory_->GetGPUVirtualAddress() + indices->guest_base, count * index_bytes,
        index_bytes == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
    index_ranges.push_back({0, count});
  } else if (indices || convert) {
    if (stats_enabled_) normalized_indices_ += count;
    std::vector<uint32_t> expanded;
    if (indices) {
      expanded = ExpandIndices({reinterpret_cast<const uint8_t*>(memory.GetReadOnlyPhysicalSpan({indices->guest_base, indices->length}).value().data()), indices->length},
          count, indices->format, indices->endianness);
    } else {
      expanded.reserve(count);
      for (uint32_t i = 0; i < count; ++i) expanded.push_back(i);
    }
    // With no rasterization, the VS still runs for every submitted vertex,
    // including incomplete polygons. Point draws preserve those invocations
    // without assembling/culling guest triangles or creating pixel work.
    auto converted = tess ? VertexOnlyIndices(expanded, primitive, false, 0) : rasterization
        ? ConvertIndices(expanded, primitive, indices && mode.multi_prim_ib_ena,
            r.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx)
        : VertexOnlyIndices(expanded, primitive, indices && mode.multi_prim_ib_ena,
            r.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx);
    expanded = std::move(converted.values);
    index_ranges = std::move(converted.ranges);
    if (expanded.empty()) return; // No complete primitives between reset markers.
    auto data = Upload(expanded.data(), expanded.size() * 4);
    ib = {data.Address(), UINT(expanded.size() * 4), DXGI_FORMAT_R32_UINT};
    count = uint32_t(expanded.size());
  }
  // Texture loads record uploads and compute work: before the draw state.
  finish_phase(draw_indices_ns_);
  textures_resolution_scaled_ = 0;
  TextureTables pixel_tables, vertex_tables;
  if (ps) pixel_tables = BindTextures(r, memory, *ps);
  vertex_tables = BindTextures(r, memory, vs);
  // BindTextures already records its own timing. Restart for state/constants.
  if (stats_enabled_) phase_start = std::chrono::steady_clock::now();
  // Keep both compatible read usages between draws. A later mirror upload or
  // MEMEXPORT still transitions from this exact state and orders IA reads.
  const auto memory_read_state = D3D12_RESOURCE_STATES(
      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDEX_BUFFER);
  Transition(memory_.Get(), memory_state_, memexport ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : memory_read_state);
  // A real state transition (after a resolve read the EDRAM) orders all
  // earlier accesses itself.
  if (edram_state_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) edram_rov_layout_.reset();
  Transition(edram_.Get(), edram_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12DescriptorHeap* heaps[]{views_.Get(), samplers_.Get()}; cmd_.SetDescriptorHeaps(2, heaps);
  cmd_.SetGraphicsRootSignature(pd.pRootSignature); cmd_.SetPipelineState(pipeline, &pipeline);
  cmd_.SetGraphicsRootDescriptorTable(5, MemoryTable(memexport));
  auto depth = draw_util::GetNormalizedDepthControl(r);
  draw_util::HostViewport viewport{{0, 0}, {1, 1}, 0, 1, {1, 1, 1}, {0, 0, 0}};
  if (rasterization) draw_util::GetHostViewport(settings_, r, scale_x_, scale_y_, true, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX, false, depth, false, false, ps && ps->IsDepthWritten(), viewport);
  D3D12_VIEWPORT vp{float(viewport.xy_offset[0]), float(viewport.xy_offset[1]), float(viewport.xy_extent[0]), float(viewport.xy_extent[1]), viewport.z_min, viewport.z_max};
  cmd_.RSSetViewports(1, &vp);
  draw_util::Scissor sc{{0, 0}, {0, 0}}; if (rasterization) draw_util::GetScissor(r, sc);
  D3D12_RECT rect{LONG(sc.offset[0] * scale_x_), LONG(sc.offset[1] * scale_y_),
      LONG((sc.offset[0] + sc.extent[0]) * scale_x_), LONG((sc.offset[1] + sc.extent[1]) * scale_y_)};
  cmd_.RSSetScissorRects(1, &rect);
  T::SystemConstants c{};
  c.textures_resolution_scaled = textures_resolution_scaled_;
  c.tessellation_factor_range[0] = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::VGT_HOS_MIN_TESS_LEVEL)) + 1.0f;
  c.tessellation_factor_range[1] = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::VGT_HOS_MAX_TESS_LEVEL)) + 1.0f;
  if (point || fill == PolygonType::kPoints) {
    SetPointConstants(r, viewport, c);
    c.point_screen_diameter_to_ndc_radius[0] *= float(scale_x_);
    c.point_screen_diameter_to_ndc_radius[1] *= float(scale_y_);
  }
  for (unsigned i = 0, packed = 0; i < 6; ++i) if (planes & (1u << i)) {
    std::memcpy(c.user_clip_planes[packed++], &r[static_cast<uint32_t>(rex::xenos::Register::PA_CL_UCP_0_X) + i * 4], 16);
  }
  texture_fetch_constants_.Update(r, forced_filtering_mask_, settings_.allow_invalid_fetch_constants.Get(),
                                  c.texture_swizzled_signs, c.texture_conversion_bits);
  auto vte = r.Get<reg::PA_CL_VTE_CNTL>(); auto color = r.Get<reg::RB_COLORCONTROL>();
  c.flags = (vte.vtx_xy_fmt ? T::kSysFlagXYDividedByW : 0) | (vte.vtx_z_fmt ? T::kSysFlagZDividedByW : 0) |
      (vte.vtx_w0_fmt ? T::kSysFlagWNotReciprocal : 0) | (polygon ? T::kSysFlagPrimitivePolygonal : 0) |
      (memexport ? T::kSysFlagSharedMemoryIsUAV : 0) |
      (draw_util::IsPrimitiveLine(r) ? T::kSysFlagPrimitiveLine : 0);
  auto alpha = color.alpha_test_enable ? color.alpha_func : CompareFunction::kAlways;
  c.flags |= uint32_t(alpha) << T::kSysFlagAlphaPassIfLessShift;
  c.alpha_test_reference = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::RB_ALPHA_REF));
  c.alpha_to_mask = color.alpha_to_mask_enable ? (color.value >> 24) | 256 : 0;
  c.vertex_index_endian = gpu_indices ? indices->endianness : Endian::kNone;
  c.vertex_index_offset = r.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  c.vertex_index_min = r.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
  c.vertex_index_max = r.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
  std::memcpy(c.ndc_scale, viewport.ndc_scale, sizeof(c.ndc_scale));
  std::memcpy(c.ndc_offset, viewport.ndc_offset, sizeof(c.ndc_offset));
  c.sample_count_log2[0] = msaa >= MSAASamples::k4X;
  c.sample_count_log2[1] = msaa >= MSAASamples::k2X;
  c.edram_32bpp_tile_pitch_dwords_scaled = (((r.Get<reg::RB_SURFACE_INFO>().surface_pitch << c.sample_count_log2[0]) + 79) / 80) * 1280 * scale_x_ * scale_y_;
  const auto color_mask = draw_util::GetNormalizedColorMask(r, ps ? ps->GetWritesColorTargets() : 0);
  for (unsigned i = 0; i < 4; ++i) {
    auto info = r.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::kRTRegisterIndices[i]);
    c.color_exp_bias[i] = std::ldexp(1.0f, info.color_exp_bias);
    c.edram_rt_base_dwords_scaled[i] = (info.color_base & (edram_tile_count_ - 1)) * 1280 * scale_x_ * scale_y_;
    c.edram_rt_format_flags[i] = RenderTargetCache::AddPSIColorFormatFlags(info.color_format);
    GetNativeColorClampsAndKeepMasks(info.color_format, (color_mask >> (i * 4)) & 15,
        c.edram_rt_clamp[i][0], c.edram_rt_clamp[i][1], c.edram_rt_clamp[i][2], c.edram_rt_clamp[i][3], c.edram_rt_keep_mask[i][0], c.edram_rt_keep_mask[i][1]);
    c.edram_rt_blend_factors_ops[i] = r[reg::RB_BLENDCONTROL::kRTRegisterIndices[i]] & 0x1fff1fff;
    c.edram_blend_constant[i] = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::RB_BLEND_RED) + i);
    if (info.color_format == ColorRenderTargetFormat::k_8_8_8_8_GAMMA) c.flags |= T::kSysFlagConvertColor0ToGamma << i;
  }
  auto di = r.Get<reg::RB_DEPTH_INFO>(); c.edram_depth_base_dwords_scaled = (di.depth_base & (edram_tile_count_ - 1)) * 1280 * scale_x_ * scale_y_;
  if (di.depth_format == DepthRenderTargetFormat::kD24FS8) c.flags |= T::kSysFlagDepthFloat24;
  // As in the pinned ROV path: depth/stencil aliasing a written color target
  // is disabled rather than corrupting that target.
  bool depth_stencil = depth.z_enable || depth.stencil_enable;
  for (unsigned i = 0; i < 4 && depth_stencil; ++i)
    if (((di.depth_base ^ r.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::kRTRegisterIndices[i]).color_base) & (edram_tile_count_ - 1)) == 0 &&
        (c.edram_rt_keep_mask[i][0] != UINT32_MAX || c.edram_rt_keep_mask[i][1] != UINT32_MAX)) depth_stencil = false;
  // Front offset applies to non-polygons only with POLY_OFFSET_PARA_ENABLE.
  const bool para = !polygon && mode.poly_offset_para_enable;
  if ((polygon && mode.poly_offset_front_enable) || para) {
    c.edram_poly_offset_front_scale = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::PA_SU_POLY_OFFSET_FRONT_SCALE)) * kPolygonOffsetScaleSubpixelUnit * float(std::max(scale_x_, scale_y_));
    c.edram_poly_offset_front_offset = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::PA_SU_POLY_OFFSET_FRONT_OFFSET));
  }
  if (polygon && mode.poly_offset_back_enable) {
    c.edram_poly_offset_back_scale = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::PA_SU_POLY_OFFSET_BACK_SCALE)) * kPolygonOffsetScaleSubpixelUnit * float(std::max(scale_x_, scale_y_));
    c.edram_poly_offset_back_offset = r.Get<float>(static_cast<uint32_t>(rex::xenos::Register::PA_SU_POLY_OFFSET_BACK_OFFSET));
  } else if (para) {
    c.edram_poly_offset_back_scale = c.edram_poly_offset_front_scale;
    c.edram_poly_offset_back_offset = c.edram_poly_offset_front_offset;
  }
  if (depth_stencil) {
    c.flags |= T::kSysFlagROVDepthStencil;
    c.flags |= uint32_t(depth.z_enable ? depth.zfunc : CompareFunction::kAlways) << T::kSysFlagROVDepthPassIfLessShift;
    if (depth.z_enable && depth.z_write_enable) c.flags |= T::kSysFlagROVDepthWrite;
    if (depth.stencil_enable) c.flags |= T::kSysFlagROVStencilTest;
    // The translator applies this hint only to shaders safe for early writes.
    if (alpha == CompareFunction::kAlways && !color.alpha_to_mask_enable)
      c.flags |= T::kSysFlagROVDepthStencilEarlyWrite;
    for (unsigned side = 0; side < 2; ++side) {
      const bool back = side && polygon && depth.backface_enable;
      auto stencil = r.Get<reg::RB_STENCILREFMASK>(back ? static_cast<uint32_t>(rex::xenos::Register::RB_STENCILREFMASK_BF) : static_cast<uint32_t>(rex::xenos::Register::RB_STENCILREFMASK));
      c.edram_stencil[side][0] = stencil.stencilref; c.edram_stencil[side][1] = stencil.stencilmask;
      c.edram_stencil[side][2] = stencil.stencilwritemask;
      c.edram_stencil[side][3] = (depth.value >> (back ? 20 : 8)) & 4095;
    }
  }
  // ROV orders the accesses of every draw to the same pixel in API order, so
  // consecutive draws that map pixels to EDRAM bytes identically need no
  // barrier. Any other mapping (pitch, MSAA, bases, formats, written targets,
  // depth/stencil) may reach the same bytes through different pixels: barrier,
  // as the pinned ROV path does when EDRAM ownership changes. Non-ROV writes
  // (resolve clears) place their own barrier before and after.
  EdramRovLayout layout{c.sample_count_log2[0], c.sample_count_log2[1], c.edram_32bpp_tile_pitch_dwords_scaled,
      c.edram_depth_base_dwords_scaled, uint32_t(depth_stencil), c.flags & T::kSysFlagDepthFloat24};
  for (unsigned i = 0; i < 4; ++i) {
    layout[6 + i * 4] = c.edram_rt_base_dwords_scaled[i]; layout[7 + i * 4] = c.edram_rt_format_flags[i];
    layout[8 + i * 4] = c.edram_rt_keep_mask[i][0]; layout[9 + i * 4] = c.edram_rt_keep_mask[i][1];
  }
  if (edram_rov_layout_ && *edram_rov_layout_ != layout) {
    Barrier();
    if (stats_enabled_) ++edram_layout_barriers_;
  }
  edram_rov_layout_ = layout;
  cmd_.SetGraphicsRootConstantBufferView(0, DrawConstants(0, &c, sizeof(c)));
  auto floats = [&](Shader& shader, unsigned start, unsigned root) {
    uint32_t packed[1024];
    const auto bytes = GatherFloatConstants(packed, shader.GetConstantRegisterMap().float_bitmap, &r[start]);
    cmd_.SetGraphicsRootConstantBufferView(root, DrawConstants(root, packed, bytes));
  };
  const uint32_t vs_constants = FloatConstantBase(r, true), ps_constants = FloatConstantBase(r, false);
  Require(vs_constants + 256 <= 512 && (!ps || ps_constants + 256 <= 512), "float constant bank outside register file");
  floats(vs, static_cast<uint32_t>(rex::xenos::Register::SHADER_CONSTANT_000_X) + vs_constants * 4, 1);
  if (ps) floats(*ps, static_cast<uint32_t>(rex::xenos::Register::SHADER_CONSTANT_000_X) + ps_constants * 4, 2);
  cmd_.SetGraphicsRootConstantBufferView(3, DrawConstants(3, &r[static_cast<uint32_t>(rex::xenos::Register::SHADER_CONSTANT_BOOL_000_031)], 40 * 4));
  cmd_.SetGraphicsRootConstantBufferView(4, DrawConstants(4, &r[static_cast<uint32_t>(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0)], 192 * 4));
  SetTextureTables(pixel_tables, 6); SetTextureTables(vertex_tables, 8);
  cmd_.SetGraphicsRootDescriptorTable(7, Gpu(0, true));
  cmd_.SetGraphicsRootDescriptorTable(9, Gpu(0));
  if (hybrid_key) {
    auto target = hybrid_color_->target();
    cmd_.OMSetRenderTargets(1, &target, FALSE, nullptr);
  } else cmd_.OMSetRenderTargets(0, nullptr, FALSE, nullptr);
  cmd_.IASetPrimitiveTopology(tess ? D3D_PRIMITIVE_TOPOLOGY(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + tess.control_points - 1) : !rasterization || point ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST : line ? D3D_PRIMITIVE_TOPOLOGY_LINELIST : (primitive == PrimitiveType::kTriangleStrip || primitive == PrimitiveType::k2DTriStrip) ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  finish_phase(draw_bind_ns_);
  if (indices || convert) { cmd_.IASetIndexBuffer(&ib); for (const auto& range : index_ranges) cmd_.DrawIndexedInstanced(range.count, 1, range.offset, 0, 0); }
  else cmd_.DrawInstanced(count, 1, 0, 0);
  if (hybrid_key) hybrid_color_->Drawn();
  for (const auto& range : memexport_ranges) QueueGuestWrite(range.address, range.length);
  if (stats_enabled_ && gpu_indices) { ++gpu_index_draws_; gpu_index_bytes_ += uint64_t(count) * index_bytes; }
  finish_phase(draw_issue_ns_);
  ++draw_count_;
}
}
