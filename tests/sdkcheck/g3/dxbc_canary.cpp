#include <format>
// patch 0189: stacked texture layer clamp in DXBC (Xenia Canary 04085efaa).
// patch 0193: locked mip grid for unnormalized fetches (8486e97a0).
// patch 0194: out-of-bounds vertex fetch words read 0 (9e9d3cdd3).
// CPU-only: translate real tfetch3D microcode and look for the emitted
// max(z, 0.5) / add(size, -0.5) / min sequence in the shader program.
#include <rex/xenos/ucode.h>
#include <gpu/xenos/pipeline/shader/dxbc_translator.h>
#include <gpu/xenos/pipeline/render_target/edram_dump_shader_dxbc.h>
#include <rex/string/text.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <iostream>
#include <vector>
#include <string>
#include <d3dcompiler.h>
#include <windows.h>

using namespace rex::gpu;
namespace xenos=rex::xenos;
namespace ucode=rex::xenos::ucode;
void CheckUnorm8Gpu(const std::vector<uint8_t>& baseline, const std::vector<uint8_t>& candidate);

namespace {

std::vector<uint32_t> Microcode(bool unnormalized, bool offset_z,
                                xenos::FetchOpDimension dimension =
                                    xenos::FetchOpDimension::k3DOrStacked,
                                bool point = false) {
  using namespace rex::xenos::ucode;
  const uint64_t alloc = (uint64_t(AllocType::kPsColors) << 41) |
                         (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  const uint64_t exec = 1 | (uint64_t(2) << 12) | (uint64_t(1) << 16) |
                        (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  return {uint32_t(alloc), uint32_t(alloc >> 32) | uint32_t(exec << 16), uint32_t(exec >> 16),
          // tfetch3D r0.xyzw, r0.xyz, tf0, all filters from the fetch constant.
          uint32_t(FetchOpcode::kTextureFetch) | (uint32_t(unnormalized) << 25) | (0x24u << 26),
          0x688u | (point ? 0u : (3u << 12) | (3u << 14) | (3u << 16)) |
              (7u << 18) | (3u << 24) | (3u << 26),
          (uint32_t(dimension) << 14) |
              (uint32_t(offset_z ? 2 : 0) << 26),
          // oC0 = max(r0, r0).
          (1u << 15) | (15u << 16), 0,
          (uint32_t(AluVectorOpcode::kMax) << 24) | (1u << 30) | (1u << 31)};
}

struct Op {
  uint32_t opcode;
  bool half, minus_half;
  bool scalar_min = false, scalar_max = false;
  bool physical_mask = false;
  bool clear_bit_one = false, clear_low_pair = false, insert_high_bits = false;
  dxbc::ResourceDimension resource_dimension = dxbc::ResourceDimension::kUnknown;
};

std::vector<Op> ProgramOps(const std::vector<uint8_t>& blob) {
  std::vector<uint32_t> words(blob.size() / 4);
  std::memcpy(words.data(), blob.data(), words.size() * 4);
  if (words.size() < 8 || words[0] != 0x43425844) return {};  // "DXBC"
  const uint32_t chunk_count = words[7];
  for (uint32_t i = 0; i < chunk_count; ++i) {
    const uint32_t chunk = words[8 + i] / 4;
    if (words[chunk] != 0x58454853 && words[chunk] != 0x52444853) continue;  // SHEX / SHDR
    const uint32_t begin = chunk + 2, end = std::min<size_t>(begin + words[begin + 1], words.size());
    std::vector<Op> ops;
    for (uint32_t at = begin + 2; at < end;) {
      const uint32_t opcode = words[at] & 0x7FF;
      uint32_t length = (words[at] >> 24) & 0x7F;
      if (opcode == 0x35) length = words[at + 1];  // customdata
      if (!length) break;
      Op op{opcode, false, false};
      if (opcode == static_cast<uint32_t>(dxbc::Opcode::kDclResource))
        op.resource_dimension = static_cast<dxbc::ResourceDimension>((words[at] >> 11) & 0x1F);
      for (uint32_t w = at + 1; w < at + length && w < end; ++w) {
        op.half |= words[w] == std::bit_cast<uint32_t>(0.5f);
        op.minus_half |= words[w] == std::bit_cast<uint32_t>(-0.5f);
        op.physical_mask |= words[w] == 0x1FFFFFFC;
        if (words[w] == 0x4001 && w + 1 < at + length) {
          op.clear_bit_one |= words[w + 1] == ~2u;
          op.clear_low_pair |= words[w + 1] == ~3u;
          op.insert_high_bits |= words[w + 1] == 31u;
          op.scalar_min |= words[w + 1] == std::bit_cast<uint32_t>(-256.0f);
          op.scalar_max |= words[w + 1] == std::bit_cast<uint32_t>(256.0f);
        }
      }
      ops.push_back(op);
      at += length;
    }
    return ops;
  }
  return {};
}

// Counts max(.., 0.5) immediately followed by add(.., -0.5) and min.
uint32_t CountLayerClamps(const std::vector<uint8_t>& blob) {
  const auto ops = ProgramOps(blob);
  uint32_t count = 0;
  for (size_t j = 0; j + 2 < ops.size(); ++j) {
    count += ops[j].opcode == 0x34 /* max */ && ops[j].half &&
             ops[j + 1].opcode == 0x00 /* add */ && ops[j + 1].minus_half &&
             ops[j + 2].opcode == 0x33 /* min */;
  }
  return count;
}

// Counts ubfe (mip min/max), ieq, ushr, umax, movc: the locked mip size.
uint32_t CountLockedMipSizes(const std::vector<uint8_t>& blob) {
  const auto ops = ProgramOps(blob);
  const uint32_t sequence[] = {0x8A, 0x55, 0x53, 0x20, 0x37};
  uint32_t count = 0;
  for (size_t j = 0; j + std::size(sequence) <= ops.size(); ++j) {
    bool match = true;
    for (size_t k = 0; k < std::size(sequence); ++k) match &= ops[j + k].opcode == sequence[k];
    count += match;
  }
  return count;
}

// vfetch_full r1.xyzw, r0.x, vf0, k_32_32_32_32_FLOAT, stride 4 dwords.
std::vector<uint32_t> VertexFetchMicrocode() {
  using namespace rex::xenos::ucode;
  const uint64_t exec = 1 | (uint64_t(1) << 12) | (uint64_t(1) << 16) |
                        (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  return {uint32_t(exec), uint32_t(exec >> 32), 0,
          uint32_t(FetchOpcode::kVertexFetch) | (1u << 12) | (1u << 19),
          0x688u | (uint32_t(xenos::VertexFormat::k_32_32_32_32_FLOAT) << 16), 4};
}

// Mask base and size, form the inclusive upper bound, compare and zero outside.
uint32_t CountVertexFetchBounds(const std::vector<uint8_t>& blob) {
  const auto ops = ProgramOps(blob);
  const uint32_t sequence[] = {0x01, 0x53, 0x1E, 0x37, 0x1E, 0x1E, 0x50, 0x01};
  uint32_t count = 0;
  for (size_t j = 0; j + std::size(sequence) <= ops.size(); ++j) {
    bool match = true;
    for (size_t k = 0; k < std::size(sequence); ++k) match &= ops[j + k].opcode == sequence[k];
    count += match;
  }
  return count;
}

std::vector<uint8_t> Translate(const std::vector<uint32_t>& code,
                                xenos::ShaderType type = xenos::ShaderType::kPixel,
                                bool rov = false, bool param_gen = false, rex::gpu::ShaderModificationKey extra = 0, unsigned premultiply = 0) {
  Shader shader(type, 1, code.data(), code.size(), std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, {});
  struct Settings final : XenosSettings {} ;
  const Settings settings;
  DXBCShaderTranslator translator(settings, DXBCOptions{}, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, false, rov);
  rex::gpu::ShaderModificationKey modification = type == xenos::ShaderType::kPixel
      ? translator.GetDefaultPixelShaderModification(2) : translator.GetDefaultVertexShaderModification(2);
  if (param_gen && type == xenos::ShaderType::kPixel) {
    DXBCShaderTranslator::Modification m(modification);
    m.pixel.param_gen_enable = 1;
    m.pixel.param_gen_interpolator = 0;
    modification = m.value;
  }
  // Keep baseline/candidate comparisons independent of the configured default.
  modification &= ~DXBCShaderTranslator::Modification::kUnorm8Fixed16;
  if (premultiply) {
    DXBCShaderTranslator::Modification m(modification | extra);
    m.pixel_rtv.premultiply_color_by_source_alpha = premultiply & 1;
    m.pixel_rtv.premultiply_alpha_by_source_alpha = (premultiply >> 1) & 1;
    modification = m.value;
    extra = 0;
  }
  auto& translation = *shader.GetOrCreateTranslation(modification | extra);
  if (!translator.TranslateAnalyzedShader(translation) || !translation.IsValid()) return {};
  return translation.GetTranslatedBinary();
}
std::vector<uint32_t> ScalarMicrocode(ucode::AluScalarOpcode opcode) {
  using namespace ucode;
  const uint64_t alloc = (uint64_t(AllocType::kPsColors) << 41) |
                         (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  const uint64_t exec = 1 | (uint64_t(2) << 12) |
                        (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  return {uint32_t(alloc), uint32_t(alloc >> 32) | uint32_t(exec << 16), uint32_t(exec >> 16),
      (1u << 15) | (1u << 20) | (uint32_t(opcode) << 26), 0, uint32_t(AluVectorOpcode::kMax) << 24,
      (1u << 15) | (1u << 16) | (uint32_t(AluScalarOpcode::kRetainPrev) << 26),
      (1u << 29) | (1u << 30) | (1u << 31), uint32_t(AluVectorOpcode::kMax) << 24};
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string(argv[1]) == "--unorm8-gpu") {
    try {
      const auto point = Microcode(false, false, xenos::FetchOpDimension::k2D, true);
      CheckUnorm8Gpu(Translate(point), Translate(point, xenos::ShaderType::kPixel, false, false,
          DXBCShaderTranslator::Modification::kUnorm8Fixed16));
      return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
  }
  if (argc != 1) return 2;
  int failures = 0, checks = 0;
  auto check = [&](bool ok, const char* name) {
    ++checks;
    if (!ok) {
      ++failures;
      std::cerr << "FAIL " << name << '\n';
    }
  };
  // EDRAM sample bits are interleaved above the low pixel bit, not below it.
  for (auto msaa : {xenos::MSAASamples::k2X, xenos::MSAASamples::k4X}) {
    EDRAMDumpShaderKey key;
    key.msaa_samples = msaa;
    key.resource_format = uint32_t(xenos::ColorRenderTargetFormat::k_8_8_8_8);
    for (uint32_t scale : {1u, 3u}) {
      EDRAMDumpShaderDXBCOptions options;
      options.resolution_scale_x = scale;
      std::vector<uint32_t> words;
      check(BuildEDRAMDumpShaderDXBC(key, options, words), "build DXBC EDRAM dump");
      if (words.empty()) continue;
      std::vector<uint8_t> bytes(words.size() * sizeof(uint32_t));
      std::memcpy(bytes.data(), words.data(), bytes.size());
      using O = dxbc::Opcode;
      bool clear_x = false, clear_y = false, restored = false;
      int inserts = 0;
      O previous{};
      for (const Op& op : ProgramOps(bytes)) {
        const auto code = O(op.opcode);
        if (code == O::kLdMS) {
          restored = previous == O::kUMAd;
          break;
        }
        clear_x |= code == O::kAnd && op.clear_bit_one;
        clear_y |= code == O::kAnd && op.clear_low_pair;
        inserts += code == O::kBFI && op.insert_high_bits;
        previous = code;
      }
      check(msaa == xenos::MSAASamples::k2X ? clear_x && clear_y : inserts == 2,
            "DXBC dump preserves pixel parity on both axes");
      check(restored == (scale > 1), "DXBC dump restores scaled subpixel before sample load");
    }
  }
  {
    using M = DXBCShaderTranslator::Modification;
    M m;
    m.pixel_rtv.premultiply_color_by_source_alpha = 1;
    m.pixel_rtv.premultiply_alpha_by_source_alpha = 2;
    m.pixel.resolution_scale_native = m.pixel.zpd_total = m.pixel.rov_sample_counts = 1;
    check(m.value == ShaderModificationKey((UINT64_C(1) << 49) | (UINT64_C(2) << 53),
          (UINT64_C(3) << 12) | (UINT64_C(1) << 16)),
          "Per-target premultiply masks remain separate from local counters");
    m.value = m.value | M::kMulscRTZ | M::kExtendedEDRAM | M::kTexturePointSnap;
    const auto local_key = m.value;
    m.pixel.rov_depth_stencil_disabled = 1;
    m.pixel.rov_no_blend = 1;
    m.pixel.rov_rt0_format = m.pixel.rov_rt1_format = m.pixel.rov_rt2_format = 15;
    check(m.value.low == local_key.low && (m.value.high & UINT32_MAX) == local_key.high &&
              (m.value.high >> 32) != 0,
          "Interlock specialization preserves Native options and query counters");
    M vertex;
    vertex.vertex.point_ps_ucp_mode = 3;
    check(vertex.value == ShaderModificationKey(0, UINT64_C(3) << 10),
          "DXBC local point clip mode occupies only the high word");
  }
  {
    const auto code = Microcode(false, false);
    const auto baseline = Translate(code);
    const auto color = Translate(code, xenos::ShaderType::kPixel, false, false, 0, 1);
    const auto alpha = Translate(code, xenos::ShaderType::kPixel, false, false, 0, 2);
    const auto combined = Translate(code, xenos::ShaderType::kPixel, false, false, 0, 3);
    check(!color.empty() && !alpha.empty() && !combined.empty() &&
              color != baseline && alpha != baseline && color != alpha &&
              combined != color && combined != alpha && combined != baseline,
          "MIN/MAX color and alpha premultiplication are independently selectable");
  }
  for (auto opcode : {ucode::AluScalarOpcode::kMaxAs, ucode::AluScalarOpcode::kMaxAsf}) {
    const auto ops = ProgramOps(Translate(ScalarMicrocode(opcode)));
    unsigned clamps = 0;
    for (size_t i = 0; i + 1 < ops.size(); ++i)
      clamps += ops[i].opcode == 0x34 && ops[i].scalar_min &&
                ops[i + 1].opcode == 0x33 && ops[i + 1].scalar_max;
    check(clamps == 1, "scalar address register clamps to [-256,256]");
  }
  {
    const auto code = Microcode(false, false);
    Shader shader(xenos::ShaderType::kPixel, 1, code.data(), code.size(), std::endian::native);
    DXBCShaderTranslator::Modification counter;
    counter.pixel.rov_sample_counts = 1;
    check(counter.value.low == 0 && counter.value.high == (uint64_t(1) << 16),
          "Native sample counter occupies only its local word");
    const ShaderModificationKey upstream{uint64_t(1) << 63, 0};
    const auto local = DXBCShaderTranslator::Modification::kMemExportDynamicAddress;
    auto* a = shader.GetOrCreateTranslation(upstream);
    auto* b = shader.GetOrCreateTranslation(local);
    auto* both = shader.GetOrCreateTranslation(upstream | local);
    check(a != b && a != both && b != both && shader.GetTranslations().size() == 3,
          "both words distinguish cached translations");
    check(shader.GetTranslation(upstream) == a && shader.GetTranslation(local) == b,
          "both words survive cache lookup");
    ShaderModificationKey restored;
    const auto original = upstream | local;
    std::memcpy(&restored, &original, sizeof(restored));
    check(restored == original && restored.low == upstream.low && restored.high == local.high,
          "portable two-word cache storage round trip");
    check(std::format("{:016X}", original) == "00000000000000018000000000000000",
          "diagnostic identity includes both words");
    shader.DestroyTranslation(local);
    check(!shader.GetTranslation(local) && shader.GetTranslation(upstream) == a,
          "destroying a local variant preserves its upstream counterpart");
  }
  for (bool unnormalized : {false, true}) {
    for (bool offset_z : {false, true}) {
      const auto code = Microcode(unnormalized, offset_z);
      Shader shader(xenos::ShaderType::kPixel, 1, code.data(), code.size(), std::endian::native);
      rex::string::StringBuffer disassembly;
      shader.AnalyzeUcode(disassembly, {});
      struct Settings final : XenosSettings {} ;
  const Settings settings;
  DXBCShaderTranslator translator(settings, DXBCOptions{}, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, false,
                                      false);
      auto& translation =
          *shader.GetOrCreateTranslation(translator.GetDefaultPixelShaderModification(1));
      const bool translated =
          translator.TranslateAnalyzedShader(translation) && translation.IsValid();
      check(translated, "tfetch3D DXBC translation");
      const char* name = unnormalized ? (offset_z ? "unnormalized offset Z clamped"
                                                  : "unnormalized Z clamped")
                                      : (offset_z ? "normalized offset Z clamped"
                                                  : "normalized Z clamped");
      check(translated && CountLayerClamps(translation.GetTranslatedBinary()) >= 1, name);
    }
  }
  {
    const auto ops = ProgramOps(Translate(Microcode(false, false, xenos::FetchOpDimension::kCube)));
    bool array = false, cube = false;
    for (const auto& op : ops) {
      array |= op.resource_dimension == dxbc::ResourceDimension::kTexture2DArray;
      cube |= op.resource_dimension == dxbc::ResourceDimension::kTextureCube;
    }
    check(array && !cube, "DXBC cube faces use the Native D3D12 2D array view");
  }
  {
    const auto blob = Translate(Microcode(true, false, xenos::FetchOpDimension::k2D));
    check(!blob.empty(), "unnormalized tfetch2D DXBC translation");
    check(CountLockedMipSizes(blob) >= 1, "unnormalized 2D size uses the locked mip grid");
    const auto normalized = Translate(Microcode(false, false, xenos::FetchOpDimension::k2D));
    check(!normalized.empty() && !CountLockedMipSizes(normalized),
          "normalized 2D size is unchanged");
  }
  {
    const auto blob = Translate(VertexFetchMicrocode(), xenos::ShaderType::kVertex);
    check(!blob.empty(), "vfetch DXBC translation");
    check(CountVertexFetchBounds(blob) >= 1, "out-of-bounds vertex fetch words read 0");
    const auto ops = ProgramOps(blob);
    check(std::count_if(ops.begin(), ops.end(), [](const Op& op) {
      return op.opcode == 1 && op.physical_mask;
    }) == 2, "vertex fetch address and bounds normalize physical aliases");
  }
  if (HMODULE compiler = LoadLibraryW(L"D3DCompiler_47.dll")) {
    auto disassemble = reinterpret_cast<pD3DDisassemble>(GetProcAddress(compiler, "D3DDisassemble"));
    for (auto mode : {DXBCShaderTranslator::Modification::DepthStencilMode::kPolygonOffset,
                     DXBCShaderTranslator::Modification::DepthStencilMode::kFloat24TruncatingPolygonOffset,
                     DXBCShaderTranslator::Modification::DepthStencilMode::kFloat24RoundingPolygonOffset}) {
      DXBCShaderTranslator::Modification modification(0);
      modification.pixel.depth_stencil_mode = mode;
      const auto binary = Translate(Microcode(false, false), xenos::ShaderType::kPixel,
                                    false, false, modification.value);
      ID3DBlob* assembly = nullptr;
      const bool valid = disassemble && !binary.empty() && SUCCEEDED(disassemble(
          binary.data(), binary.size(), 0, nullptr, &assembly));
      check(valid, "host shader polygon offset DXBC disassembles");
      if (assembly) {
        const std::string text(static_cast<const char*>(assembly->GetBufferPointer()), assembly->GetBufferSize());
        check(text.find("dcl_output oDepth") != std::string::npos &&
              text.find("deriv_rtx_coarse") != std::string::npos &&
              text.find("deriv_rty_coarse") != std::string::npos,
              "shader polygon offset writes depth from coarse raster derivatives");
        check(text.find("oDepthLE") == std::string::npos,
              "signed polygon bias cannot claim conservative less-equal depth");
        assembly->Release();
      }
    }
    {
      const auto point = Microcode(false, false, xenos::FetchOpDimension::k2D, true);
      const auto baseline = Translate(point);
      const auto option = DXBCShaderTranslator::Modification::kUnorm8Fixed16;
      const auto candidate = Translate(point, xenos::ShaderType::kPixel, false, false, option);
      const auto filtered = Microcode(false, false, xenos::FetchOpDimension::k2D);
      check(Translate(filtered) == Translate(filtered, xenos::ShaderType::kPixel, false, false, option),
            "fixed16 experiment leaves fetch-constant filtering byte-identical");
      ID3DBlob* assembly = nullptr;
      const bool valid = disassemble && !candidate.empty() &&
          SUCCEEDED(disassemble(candidate.data(), candidate.size(), 0, nullptr, &assembly));
      check(valid, "fixed16 experimental DXBC accepted by disassembler");
      const std::string text = assembly ? static_cast<const char*>(assembly->GetBufferPointer()) : "";
      check(baseline != candidate && text.find("round_ni") != std::string::npos,
            "point UNORM8 experiment emits upward rounding only in its variant");
      check(text.find("l(2, 10, 6, 0)") != std::string::npos,
            "fixed16 rounding is guarded by R8/RG8/RGBA8 resource formats");
      if (assembly) assembly->Release();
      struct Settings final : XenosSettings {} ;
  const Settings settings;
  DXBCShaderTranslator translator(settings, DXBCOptions{}, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, false, false);
      check(!(translator.GetDefaultPixelShaderModification(2) & option) &&
            !(translator.GetDefaultVertexShaderModification(2) & option),
            "Canary rounding is the default in both VS/PS persistent keys");
      DXBCOptions options; options.unorm8_fixed16=true; translator.SetOptions(options);
      check((translator.GetDefaultPixelShaderModification(2) & option) &&
            (translator.GetDefaultVertexShaderModification(2) & option),
            "fixed16 experiment has independent VS/PS persistent keys");
      options.unorm8_fixed16=false; translator.SetOptions(options);
      check(!(translator.GetDefaultPixelShaderModification(2) & option) &&
            !(translator.GetDefaultVertexShaderModification(2) & option),
            "disabling the experiment restores canonical persistent keys");
    }
    {
      DXBCShaderTranslator::Modification counted(0);
      counted.pixel.rov_sample_counts=1;
      const auto scalar=Translate(Microcode(false,false),xenos::ShaderType::kPixel,true,false,counted.value);
      const auto striped=Translate(Microcode(false,false),xenos::ShaderType::kPixel,true,false,
          counted.value | DXBCShaderTranslator::Modification::kNativeStripedSampleCounts);
      ID3DBlob* assembly=nullptr;
      const bool valid=disassemble&&!striped.empty()&&SUCCEEDED(disassemble(striped.data(),striped.size(),0,nullptr,&assembly));
      check(valid,"striped sample counter DXBC disassembles");
      check(striped.size()>scalar.size(),"striped counter routing is an explicit shader variant");
      if(assembly) assembly->Release();
    }
    // Native hybrid-color ABI: guest depth/stencil remains ROV, with a
    // quantized color target and coverage output for the host render target.
    {
      const auto ordinary = Translate(Microcode(false, false), xenos::ShaderType::kPixel, true);
      const auto hybrid = Translate(Microcode(false, false), xenos::ShaderType::kPixel, true, false, DXBCShaderTranslator::Modification::kNativeHardwareColor);
      ID3DBlob* assembly = nullptr;
      const bool valid = disassemble && !hybrid.empty() && SUCCEEDED(disassemble(hybrid.data(), hybrid.size(), 0, nullptr, &assembly));
      check(valid, "hybrid color DXBC disassembles");
      if (assembly) {
        const std::string text(static_cast<const char*>(assembly->GetBufferPointer()), assembly->GetBufferSize());
        check(text.find("dcl_output o0") != std::string::npos, "hybrid color declares render-target output");
        check(text.find("dcl_output oMask") != std::string::npos, "hybrid color declares sample coverage output");
        check(text.find("mov oMask, l(0)") != std::string::npos, "hybrid early returns start with zero target coverage");
        check(hybrid.size() < ordinary.size(), "hybrid bypasses the ROV color store program");
        assembly->Release();
      }
    }
    for (bool rov : {false, true}) {
      const auto blob = Translate(Microcode(false, false), xenos::ShaderType::kPixel, rov);
      ID3DBlob* assembly = nullptr;
      const bool valid = disassemble && !blob.empty() && SUCCEEDED(disassemble(
          blob.data(), blob.size(), 0, nullptr, &assembly));
      check(valid, "real RTV/ROV DXBC translation accepted by D3DDisassemble");
      if (assembly) {
        const std::string text(static_cast<const char*>(assembly->GetBufferPointer()), assembly->GetBufferSize());
        if (rov) check(text.find("vCoverage") != std::string::npos,
                       "ROV DXBC includes raster coverage input");
        assembly->Release();
      }
    }
    for (bool rov : {false, true}) {
      const auto blob = Translate(Microcode(false,false), xenos::ShaderType::kPixel, rov, true);
      ID3DBlob* assembly=nullptr;
      bool valid=disassemble&&!blob.empty()&&SUCCEEDED(disassemble(blob.data(),blob.size(),0,nullptr,&assembly));
      check(valid,"PsParamGen RTV/ROV DXBC validates");
      if(assembly) {
        std::string text(static_cast<const char*>(assembly->GetBufferPointer()),assembly->GetBufferSize());
        const unsigned slot=offsetof(DXBCShaderTranslator::SystemConstants,param_gen_window_offset)/16;
        const std::string operand="]["+std::to_string(slot)+"].xy";
        bool adds=false;
        for(size_t pos=0;pos<text.size();) {
          auto end=text.find('\n',pos); if(end==std::string::npos)end=text.size();
          auto line=text.substr(pos,end-pos);
          adds|=line.find("add ")!=std::string::npos&&line.find(operand)!=std::string::npos;
          pos=end+1;
        }
        check(adds,"PsParamGen adds original XY offset from actual DXBC constant slot");
        assembly->Release();
      }
    }
    FreeLibrary(compiler);
  } else {
    std::cout << "D3DDisassemble unavailable; DXBC disassembly check skipped\n";
  }
  std::cout << (checks - failures) << '/' << checks << " checks passed\n";
  return failures ? 1 : 0;
}
