// patch 0188: SPIR-V fixes from Xenia Canary (e519d59e4, 2d5b41080, 654a8cacf).
// patch 0193: locked mip grid for unnormalized fetches (8486e97a0).
// patch 0194: out-of-bounds vertex fetch words read 0 (9e9d3cdd3).
// CPU-only: translate real guest microcode and check the emitted SPIR-V data
// flow. No Vulkan device or game is used.
#include <SPIRV/GLSL.std.450.h>
#include <rex/xenos/ucode.h>
#include <gpu/xenos/pipeline/shader/spirv_translator.h>
#include <gpu/xenos/pipeline/render_target/edram_dump_shader.h>
#include <rex/string/text.h>

#include <bit>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <unordered_map>
#include <vector>

using namespace rex::gpu;
namespace xenos=rex::xenos;
namespace ucode=rex::xenos::ucode;

namespace {

struct Module {
  struct Instruction {
    spv::Op op;
    std::vector<uint32_t> args;
  };
  std::vector<Instruction> instructions;
  std::unordered_map<uint32_t, size_t> defs;  // Result ID -> instruction.
  std::unordered_map<uint32_t, uint32_t> constants;

  explicit Module(const std::vector<uint8_t>& binary) {
    std::vector<uint32_t> words(binary.size() / 4);
    std::memcpy(words.data(), binary.data(), words.size() * 4);
    for (size_t i = 5; i < words.size();) {
      const uint32_t count = words[i] >> 16;
      if (!count) break;
      Instruction instruction{spv::Op(words[i] & 0xFFFF),
                              {words.begin() + i + 1, words.begin() + i + count}};
      if (instruction.op == spv::Op::OpConstant) constants[instruction.args[1]] = instruction.args[2];
      // Only value instructions checked below; decorations and names also
      // have a second word, which is not a result ID.
      switch (instruction.op) {
        case spv::Op::OpConstant:
        case spv::Op::OpUMod:
        case spv::Op::OpFAdd:
        case spv::Op::OpFSub:
        case spv::Op::OpFMul:
        case spv::Op::OpFOrdGreaterThanEqual:
        case spv::Op::OpBitwiseAnd:
        case spv::Op::OpBitwiseOr:
        case spv::Op::OpVectorTimesScalar:
        case spv::Op::OpBitFieldUExtract:
        case spv::Op::OpBitFieldInsert:
        case spv::Op::OpBitReverse:
        case spv::Op::OpShiftRightLogical:
        case spv::Op::OpPhi:
        case spv::Op::OpLoad:
        case spv::Op::OpAccessChain:
        case spv::Op::OpCompositeExtract:
        case spv::Op::OpExtInst:
        case spv::Op::OpIEqual:
        case spv::Op::OpUGreaterThan:
        case spv::Op::OpSelect:
        case spv::Op::OpCompositeConstruct:
        case spv::Op::OpULessThan:
          defs[instruction.args[1]] = instructions.size();
          break;
        default:
          break;
      }
      instructions.push_back(std::move(instruction));
      i += count;
    }
  }
  const Instruction* Def(uint32_t id, spv::Op op) const {
    auto it = defs.find(id);
    if (it == defs.end() || instructions[it->second].op != op) return nullptr;
    return &instructions[it->second];
  }
  bool IsConstant(uint32_t id, uint32_t bits) const {
    auto it = constants.find(id);
    return it != constants.end() && it->second == bits;
  }
};

std::vector<uint32_t> Microcode(bool texture_fetch_3d,
                                xenos::FetchOpDimension dimension =
                                    xenos::FetchOpDimension::k3DOrStacked,
                                bool unnormalized = false) {
  using namespace rex::xenos::ucode;
  const uint64_t alloc = (uint64_t(AllocType::kPsColors) << 41) |
                         (uint64_t(ControlFlowOpcode::kAlloc) << 44);
  const uint32_t count = texture_fetch_3d ? 2 : 1;
  const uint64_t exec = 1 | (uint64_t(count) << 12) | (uint64_t(texture_fetch_3d) << 16) |
                        (uint64_t(ControlFlowOpcode::kExecEnd) << 44);
  std::vector<uint32_t> code{uint32_t(alloc), uint32_t(alloc >> 32) | uint32_t(exec << 16),
                             uint32_t(exec >> 16)};
  if (texture_fetch_3d) {
    // tfetch r0.xyzw, r0.xyz, tf0, all filters from the fetch constant.
    code.insert(code.end(),
                {uint32_t(FetchOpcode::kTextureFetch) | (uint32_t(unnormalized) << 25) |
                     (0x24u << 26),
                 0x688u | (3u << 12) | (3u << 14) | (3u << 16) | (7u << 18) | (3u << 24) |
                     (3u << 26),
                 uint32_t(dimension) << 14});
  }
  // oC0 = max(r0, r0).
  code.insert(code.end(), {(1u << 15) | (15u << 16), 0, uint32_t(AluVectorOpcode::kMax) << 24});
  return code;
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

std::vector<uint8_t> Translate(SPIRVShaderTranslator& translator, const std::vector<uint32_t>& code,
                               xenos::ShaderType type = xenos::ShaderType::kPixel,
                               bool param_gen = false, ShaderModificationKey extra = 0, unsigned premultiply = 0) {
  Shader shader(type, 1, code.data(), code.size(), std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, {});
  rex::gpu::ShaderModificationKey modification = type == xenos::ShaderType::kPixel
      ? translator.GetDefaultPixelShaderModification(2) : translator.GetDefaultVertexShaderModification(2);
  if (param_gen && type == xenos::ShaderType::kPixel) {
    SPIRVShaderTranslator::Modification m(modification);
    m.pixel.param_gen_enable = 1;
    m.pixel.param_gen_interpolator = 0;
    modification = m.value;
  }
  if (premultiply) {
    SPIRVShaderTranslator::Modification m(modification | extra);
    m.pixel.premultiply_color_by_source_alpha = premultiply & 1;
    m.pixel.premultiply_alpha_by_source_alpha = (premultiply >> 1) & 1;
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
  int failures = 0, checks = 0;
  auto check = [&](bool ok, const char* name) {
    ++checks;
    if (!ok) {
      ++failures;
      std::cerr << "FAIL " << name << '\n';
    }
  };
  // A cube with automatic derivatives uses implicit LOD plus one bias.
  // Explicit gradients and explicit LOD have different operand counts.
  for (unsigned mode = 0; mode < 3; ++mode) {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, false);
    auto code = Microcode(true, xenos::FetchOpDimension::kCube);
    if (mode != 2) code[4] |= 1u << 28;  // use_comp_lod
    if (mode == 1) code[5] |= 1u;        // use_reg_gradients
    const auto binary = Translate(translator, code);
    check(!binary.empty(), "cube texture sample translated");
    if (binary.empty()) continue;
    if (!mode && argc == 3 && std::string_view(argv[1]) == "--write-cube") {
      std::ofstream out(argv[2], std::ios::binary);
      out.write(reinterpret_cast<const char*>(binary.data()), binary.size());
      check(bool(out), "write cube module for spirv-val");
    }
    const auto mask = mode == 0 ? spv::ImageOperandsMask::Bias :
                      mode == 1 ? spv::ImageOperandsMask::Grad : spv::ImageOperandsMask::Lod;
    const auto opcode = mode == 0 ? spv::Op::OpImageSampleImplicitLod : spv::Op::OpImageSampleExplicitLod;
    unsigned samples = 0;
    unsigned images = 0;
    for (const auto& op : Module(binary).instructions) {
      if (op.op == spv::Op::OpTypeImage && op.args.size() >= 8 && op.args[6] == 1) {
        check(op.args[2] == static_cast<uint32_t>(spv::Dim::Dim2D) && op.args[4] == 1,
              "cube faces use the Native Vulkan 2D array view");
        ++images;
      }
      if (op.op != spv::Op::OpImageSampleImplicitLod && op.op != spv::Op::OpImageSampleExplicitLod) continue;
      check(op.op == opcode && op.args.size() == (mode == 1 ? 7u : 6u) &&
            op.args[4] == static_cast<uint32_t>(mask), "cube sample mask matches emitted operands");
      ++samples;
    }
    check(images != 0 && samples >= 2, "signed and unsigned cube samples");
  }
  for (auto msaa : {xenos::MSAASamples::k2X, xenos::MSAASamples::k4X}) {
    EDRAMDumpShaderKey key;
    key.msaa_samples = msaa;
    key.resource_format = uint32_t(xenos::ColorRenderTargetFormat::k_8_8_8_8);
    for (uint32_t scale : {1u, 3u}) {
      EDRAMDumpShaderOptions options;
      options.resolution_scale_x = scale;
      const auto words = BuildEDRAMDumpShaderSPIRV(key, options);
      check(!words.empty(), "build SPIR-V EDRAM dump");
      if (words.empty()) continue;
      std::vector<uint8_t> bytes(words.size() * sizeof(uint32_t));
      std::memcpy(bytes.data(), words.data(), bytes.size());
      const Module module(bytes);
      bool clear_x = false, clear_y = false;
      int inserts = 0, restored = 0;
      for (const auto& inst : module.instructions) {
        const auto& a = inst.args;
        if (inst.op == spv::Op::OpBitwiseAnd) {
          clear_x |= module.IsConstant(a[3], ~2u);
          clear_y |= module.IsConstant(a[3], ~3u);
        }
        if (inst.op == spv::Op::OpBitFieldInsert && module.IsConstant(a[4], 1) &&
            module.IsConstant(a[5], 31)) ++inserts;
        if (inst.op == spv::Op::OpIAdd) {
          const auto* remainder = module.Def(a[3], spv::Op::OpUMod);
          if (remainder && module.IsConstant(remainder->args[3], scale)) ++restored;
        }
      }
      check(msaa == xenos::MSAASamples::k2X ? clear_x && clear_y : inserts == 2,
            "SPIR-V dump preserves pixel parity on both axes");
      check(restored == (scale > 1 ? 1 : 0), "SPIR-V dump restores scaled X subpixel");
    }
  }
  using DepthStencilMode = SPIRVShaderTranslator::Modification::DepthStencilMode;
  for (auto mode : {DepthStencilMode::kNoModifiers, DepthStencilMode::kEarlyHint,
                    DepthStencilMode::kPolygonOffset, DepthStencilMode::kFloat24TruncatingPolygonOffset,
                    DepthStencilMode::kFloat24RoundingPolygonOffset}) {
    const bool offset = mode != DepthStencilMode::kNoModifiers && mode != DepthStencilMode::kEarlyHint;
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, false);
    SPIRVShaderTranslator::Modification modification(0);
    modification.pixel.depth_stencil_mode = mode;
    const auto binary = Translate(translator, Microcode(false), xenos::ShaderType::kPixel,
                                  false, modification.value);
    check(!binary.empty(), "pixel depth mode SPIR-V translation");
    const Module module(binary);
    bool dx = false, dy = false, depth = false, front = false, sample = false;
    for (const auto& instruction : module.instructions) {
      dx |= instruction.op == spv::Op::OpDPdxCoarse;
      dy |= instruction.op == spv::Op::OpDPdyCoarse;
      if (instruction.op == spv::Op::OpDecorate && instruction.args.size() >= 3 &&
          instruction.args[1] == static_cast<uint32_t>(spv::Decoration::BuiltIn)) {
        depth |= instruction.args[2] == static_cast<uint32_t>(spv::BuiltIn::FragDepth);
        front |= instruction.args[2] == static_cast<uint32_t>(spv::BuiltIn::FrontFacing);
        sample |= instruction.args[2] == static_cast<uint32_t>(spv::BuiltIn::SampleId);
      }
    }
    if (offset)
      check(dx && dy && depth && front, "host polygon offset retains derivatives, face and depth interface");
    // Canary 7247cf8: raster depth biased in the shader is written per sample, or
    // every covered MSAA sample would take one depth; other modes stay at pixel rate.
    check(sample == offset, "shader polygon offset writes raster depth per sample");
  }
  {
    using M = SPIRVShaderTranslator::Modification;
    M m;
    m.pixel.premultiply_color_by_source_alpha = 1;
    m.pixel.premultiply_alpha_by_source_alpha = 2;
    m.pixel.resolution_scale_native = m.pixel.zpd_total = m.pixel.fsi_sample_counts = 1;
    check(m.value == ShaderModificationKey((UINT64_C(1) << 49) | (UINT64_C(2) << 53),
          (UINT64_C(3) << 12) | (UINT64_C(1) << 16)),
          "Per-target premultiply masks remain separate from local counters");
    m.value = m.value | M::kMulscRTZ | M::kExtendedEDRAM | M::kTexturePointSnap;
    const auto local_key = m.value;
    m.pixel_interlock.depth_stencil_off = 1;
    m.pixel_interlock.no_rt_blending = 1;
    m.pixel_interlock.msaa_samples = 3;
    m.pixel_interlock.rt_formats_baked = 1;
    m.pixel_interlock.rt0_format = m.pixel_interlock.rt1_format = m.pixel_interlock.rt2_format = 15;
    check(m.value.low == local_key.low && (m.value.high & UINT32_MAX) == local_key.high &&
              (m.value.high >> 32) != 0,
          "Interlock specialization preserves Native options and query counters");
    M vertex;
    vertex.vertex.point_ps_ucp_mode = 3;
    check(vertex.value == ShaderModificationKey(0, UINT64_C(3) << 10),
          "SPIR-V local point clip mode occupies only the high word");
    M clip;
    clip.vertex.user_clip_plane_count = 6;
    check(clip.value == ShaderModificationKey(UINT64_C(6) << 29, 0),
          "SPIR-V vertex fields use the Canary low-word layout");
  }
  {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, false);
    const auto code = Microcode(false);
    const auto baseline = Translate(translator, code);
    const auto color = Translate(translator, code, xenos::ShaderType::kPixel, false, 0, 1);
    const auto alpha = Translate(translator, code, xenos::ShaderType::kPixel, false, 0, 2);
    const auto combined = Translate(translator, code, xenos::ShaderType::kPixel, false, 0, 3);
    check(!color.empty() && !alpha.empty() && !combined.empty() &&
              color != baseline && alpha != baseline && color != alpha &&
              combined != color && combined != alpha && combined != baseline,
          "MIN/MAX color and alpha premultiplication are independently selectable");
  }
  for (auto opcode : {ucode::AluScalarOpcode::kMaxAs, ucode::AluScalarOpcode::kMaxAsf}) {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, false);
    const Module module(Translate(translator, ScalarMicrocode(opcode)));
    unsigned clamps = 0;
    for (const auto& instruction : module.instructions) {
      const auto& a = instruction.args;
      if (instruction.op == spv::Op::OpExtInst && a.size() == 7 && a[3] == GLSLstd450NClamp &&
          module.IsConstant(a[6], std::bit_cast<uint32_t>(256.0f))) {
        check(module.IsConstant(a[5], std::bit_cast<uint32_t>(-256.0f)), "scalar address clamp lower bound");
        ++clamps;
      }
    }
    check(clamps == 1, "scalar address register clamps to [-256,256]");
  }
  {
    SPIRVShaderTranslator::Modification counter;
    counter.pixel.fsi_sample_counts = 1;
    check(counter.value.low == 0 && counter.value.high == (uint64_t(1) << 16),
          "Native FSI counter occupies only its local word");
  }
  for (bool demote : {false, true}) {
    auto features = SPIRVShaderTranslator::Features(true);
    features.demote_to_helper_invocation = demote;
    SPIRVShaderTranslator translator(features, true, true, false);
    SPIRVShaderTranslator::Modification modification;
    modification.pixel.zpd_total = 1;
    for (auto depth : {SPIRVShaderTranslator::Modification::DepthStencilMode::kNoModifiers,
                       SPIRVShaderTranslator::Modification::DepthStencilMode::kEarlyHint,
                       SPIRVShaderTranslator::Modification::DepthStencilMode::kFloat24Truncating,
                       SPIRVShaderTranslator::Modification::DepthStencilMode::kFloat24Rounding}) {
      const auto binary = translator.CreateDepthOnlyFragmentShader(depth, false, false, modification.value);
      check(!binary.empty(), "host query depth-only translation");
      const Module module(binary);
      bool atomic = false, early = false, coverage = false;
      for (const auto& op : module.instructions) {
        atomic |= op.op == spv::Op::OpAtomicIAdd;
        early |= op.op == spv::Op::OpExecutionMode && op.args.size() >= 2 &&
                 op.args[1] == static_cast<uint32_t>(spv::ExecutionMode::EarlyFragmentTests);
        coverage |= op.op == spv::Op::OpDecorate && op.args.size() >= 3 &&
                    op.args[1] == static_cast<uint32_t>(spv::Decoration::BuiltIn) && op.args[2] == static_cast<uint32_t>(spv::BuiltIn::SampleMask);
      }
      check(atomic && coverage && !early, "Total counts coverage before host depth/stencil");
    }
  }
  const uint32_t float_0 = std::bit_cast<uint32_t>(0.0f);
  const uint32_t float_1 = std::bit_cast<uint32_t>(1.0f);

  {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, false);
    const auto binary = Translate(translator, Microcode(true));
    check(!binary.empty(), "tfetch3D translation");
    const Module module(binary);
    // e519d59e4: layer lerp is first + (second - first) * factor.
    uint32_t lerp_good = 0, lerp_bad = 0;
    // 2d5b41080: NClamp(layer, 0, size - 1).
    uint32_t layer_clamps = 0;
    for (const auto& instruction : module.instructions) {
      if (instruction.op == spv::Op::OpFAdd && instruction.args.size() == 4) {
        const auto* scaled = module.Def(instruction.args[3], spv::Op::OpVectorTimesScalar);
        const auto* difference = scaled ? module.Def(scaled->args[2], spv::Op::OpFSub) : nullptr;
        if (difference) {
          lerp_good += instruction.args[2] == difference->args[3];
          lerp_bad += instruction.args[2] == difference->args[2];
        }
      }
      if (instruction.op == spv::Op::OpExtInst && instruction.args.size() == 7 &&
          instruction.args[3] == GLSLstd450NClamp &&
          module.IsConstant(instruction.args[5], float_0)) {
        const auto* size_minus_1 = module.Def(instruction.args[6], spv::Op::OpFSub);
        layer_clamps += size_minus_1 && module.IsConstant(size_minus_1->args[3], float_1);
      }
    }
    check(lerp_good >= 1 && !lerp_bad, "stacked layer lerp starts from the first layer");
    check(layer_clamps >= 1, "stacked layer index is clamped to [0, size - 1]");
  }

  {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, false);
    const auto binary =
        Translate(translator, Microcode(true, xenos::FetchOpDimension::k2D, true));
    check(!binary.empty(), "unnormalized tfetch2D translation");
    const Module module(binary);
    // 8486e97a0: size = locked ? max(size >> mip_min, 1) : size, locked when
    // mip_min (word 4 bits 2:5) equals mip_max (bits 6:9).
    uint32_t locked_selects = 0;
    for (const auto& instruction : module.instructions) {
      if (instruction.op != spv::Op::OpSelect || instruction.args.size() != 5) continue;
      const auto* locked = module.Def(instruction.args[2], spv::Op::OpIEqual);
      if (!locked) continue;
      const auto* mip_min = module.Def(locked->args[2], spv::Op::OpBitFieldUExtract);
      const auto* mip_max = module.Def(locked->args[3], spv::Op::OpBitFieldUExtract);
      locked_selects += mip_min && mip_max && module.IsConstant(mip_min->args[3], 2) &&
                        module.IsConstant(mip_max->args[3], 6);
    }
    check(locked_selects >= 2, "unnormalized 2D size uses the locked mip grid");
  }

  {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, false);
    const auto binary =
        Translate(translator, VertexFetchMicrocode(), xenos::ShaderType::kVertex);
    check(!binary.empty(), "vfetch translation");
    const Module module(binary);
    // The SDK compares all four offsets against the inclusive upper bound.
    // The fallback splats the last word or zero according to the fetch size.
    bool bounded_words = false;
    for (const auto& instruction : module.instructions) {
      if (instruction.op != spv::Op::OpSelect || instruction.args.size() != 5 ||
          !module.Def(instruction.args[2], spv::Op::OpUGreaterThan)) continue;
      const auto* splat = module.Def(instruction.args[3], spv::Op::OpCompositeConstruct);
      if (!splat || splat->args.size() != 6) continue;
      const auto& a = splat->args;
      const auto* fallback = module.Def(a[2], spv::Op::OpSelect);
      bounded_words |= a[2] == a[3] && a[2] == a[4] && a[2] == a[5] && fallback &&
          module.Def(fallback->args[2], spv::Op::OpULessThan) &&
          module.IsConstant(fallback->args[4], 0);
    }
    check(bounded_words, "four out-of-bounds words select the size-dependent last word or zero");
    bool physical_alias = false;
    for (const auto& instruction : module.instructions) {
      if (instruction.op != spv::Op::OpBitwiseAnd || instruction.args.size() != 4 ||
          !module.IsConstant(instruction.args[3], 0x07FFFFFF)) continue;
      const auto* shift = module.Def(instruction.args[2], spv::Op::OpShiftRightLogical);
      physical_alias |= shift && module.IsConstant(shift->args[3], 2);
    }
    check(physical_alias, "vertex fetch base normalizes physical aliases before bounds");
  }

  for (bool native2 : {false, true}) for (unsigned scale : {1u, 2u}) {
    // 2x MSAA emulated as 4x (no native 2x without attachments).
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, native2, true,
                                     scale, scale);
    const auto binary = Translate(translator, Microcode(false));
    check(!binary.empty(), "FSI translation");
    const Module module(binary);
    // cc4981a: interlock guest 2x takes host samples 2 and 1. This
    // supersedes 0188's mapping; inspect the translated data flow.
    uint32_t paired = 0;
    for (const auto& instruction : module.instructions) {
      if (instruction.op != spv::Op::OpBitFieldInsert || instruction.args.size() != 6 ||
          !module.IsConstant(instruction.args[4], 1) ||
          !module.IsConstant(instruction.args[5], 31)) {
        continue;
      }
      const auto* extract = module.Def(instruction.args[3], spv::Op::OpBitFieldUExtract);
      if (!extract || !module.IsConstant(extract->args[4], 1)) continue;
      const auto* base = module.Def(instruction.args[2], spv::Op::OpBitFieldUExtract);
      paired += base && module.IsConstant(base->args[3], 2) &&
                module.IsConstant(base->args[4], 1) && module.IsConstant(extract->args[3], 1);
    }
    if (!native2) check(paired >= 1, "2x-as-4x guest samples come from host samples 2 and 1");
    // Evaluate the actual translated coverage expression for every input mask.
    // Input mask and MSAA selection are the only external values of this DAG.
    bool evaluated = false;
    for (const auto& phi : module.instructions) {
      if (phi.op != spv::Op::OpPhi || phi.args.size() != 8) continue;
      const auto* two = module.Def(phi.args[4], native2 ? spv::Op::OpShiftRightLogical
                                                     : spv::Op::OpBitFieldInsert);
      if (!two) continue;
      const uint32_t input = phi.args[2];
      std::function<uint32_t(uint32_t, uint32_t, unsigned)> eval =
          [&](uint32_t id, uint32_t mask, unsigned depth) -> uint32_t {
        if (id == input) return mask;
        if (module.constants.contains(id)) return module.constants.at(id);
        if (depth > 16 || !module.defs.contains(id)) throw 1;
        const auto& op = module.instructions[module.defs.at(id)];
        auto arg = [&](unsigned i) { return eval(op.args[i], mask, depth + 1); };
        if (op.op == spv::Op::OpShiftRightLogical) return arg(2) >> arg(3);
        if (op.op == spv::Op::OpBitReverse) {
          uint32_t x = arg(2), reversed = 0;
          for (unsigned i = 0; i < 32; ++i) reversed |= ((x >> i) & 1) << (31 - i);
          return reversed;
        }
        if (op.op == spv::Op::OpBitFieldUExtract) {
          auto width = arg(4); return (arg(2) >> arg(3)) & (width == 32 ? ~0u : (1u << width) - 1);
        }
        if (op.op == spv::Op::OpBitFieldInsert) {
          auto width = arg(5), offset = arg(4);
          uint32_t bits = (width == 32 ? ~0u : (1u << width) - 1) << offset;
          return (arg(2) & ~bits) | ((arg(3) << offset) & bits);
        }
        throw 1;
      };
      try {
        for (uint32_t mask = 0; mask < 16; ++mask) {
          const uint32_t expected2 = native2 ? ((mask >> 1) & 1) | ((mask & 1) << 1)
                                           : ((mask >> 2) & 1) | (mask & 2);
          const uint32_t expected4 = (mask & 5) | (((mask >> 3) & 1) << 1) |
                                    (((mask >> 1) & 1) << 3);
          check(eval(phi.args[4], mask, 0) == expected2, "translated 2x coverage truth table");
          check(eval(phi.args[6], mask, 0) == expected4, "translated 4x coverage truth table");
          if (mask < 2) check(eval(input, mask, 0) == mask, "translated 1x coverage unchanged");
        }
        evaluated = true; break;
      } catch (int) { continue; }
    }
    check(evaluated, "translated MSAA coverage expression evaluated");
  }

  for (bool interlock : {false, true}) for (bool native2 : {false, true}) {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), native2, native2, interlock);
    Module module(Translate(translator, Microcode(false)));
    unsigned samples_checked = 0;
    for (const auto& select : module.instructions) {
      if (select.op != spv::Op::OpSelect || select.args.size() != 5) continue;
      const auto* covered = module.Def(select.args[2], spv::Op::OpFOrdGreaterThanEqual);
      if (!covered) continue;
      const auto* threshold = module.Def(covered->args[3], spv::Op::OpFSub);
      if (!threshold || !module.constants.contains(threshold->args[2])) continue;
      const auto* offset = module.Def(threshold->args[3], spv::Op::OpFMul);
      if (!offset || !module.constants.contains(offset->args[3])) continue;
      const float base = std::bit_cast<float>(module.constants.at(threshold->args[2]));
      const float step = std::bit_cast<float>(module.constants.at(offset->args[3]));
      const auto* mask = module.Def(select.args[interlock ? 4 : 3],
                                   interlock ? spv::Op::OpBitwiseAnd : spv::Op::OpBitwiseOr);
      if (!mask || !module.constants.contains(mask->args[3])) continue;
      unsigned guest = 0, host = 0;
      if (step == 0.0625f) {
        // v0.16's DXBC WARP coverage vectors also exercise this mapping:
        // the 4x thresholds rise in guest order, the standard raster sample
        // positions exchange bottom-left and top-right outside interlock.
        if (base == 0.25f) guest = 0;
        else if (base == 0.5f) guest = 1;
        else if (base == 0.75f) guest = 2;
        else if (base == 1.f) guest = 3;
        else continue;
        constexpr unsigned host4[] = {0, 2, 1, 3};
        host = host4[guest];
      } else if (step == 0.125f && (base == 0.5f || base == 1.f)) {
        guest = base == 0.5f ? 0 : 1;
        host = native2 ? guest ^ 1u : (guest ? 3 : 0);
      } else if (step != 0.25f || base != 1.f) continue;
      const uint32_t expected = interlock ? ~((1u << guest) | (1u << (guest + 4))) : 1u << host;
      check(module.IsConstant(mask->args[3], expected),
            "A2C translated threshold masks the matching guest/host and deferred depth sample");
      ++samples_checked;
    }
    check(samples_checked == 7, "A2C translated thresholds cover 1x, 2x and 4x");
  }
  for (bool interlock : {false, true}) for (unsigned scale : {1u, 2u}) {
    SPIRVShaderTranslator translator(SPIRVShaderTranslator::Features(true), true, true, interlock, scale, scale);
    const Module module(Translate(translator, Microcode(true), xenos::ShaderType::kPixel, true));
    uint32_t member = UINT32_MAX;
    for (const auto& op : module.instructions) {
      if (op.op == spv::Op::OpMemberName && op.args.size() > 2 &&
          std::string(reinterpret_cast<const char*>(op.args.data() + 2)) == "param_gen_window_offset")
        member = op.args[1];
    }
    unsigned axes = 0;
    for (const auto& op : module.instructions) {
      if (op.op != spv::Op::OpFAdd || op.args.size() != 4) continue;
      const auto* extract = module.Def(op.args[3], spv::Op::OpCompositeExtract);
      if (!extract || extract->args.size() != 4 || extract->args[3] > 1) continue;
      const auto* load = module.Def(extract->args[2], spv::Op::OpLoad);
      const auto* access = load ? module.Def(load->args[2], spv::Op::OpAccessChain) : nullptr;
      if (access && module.IsConstant(access->args.back(), member)) axes |= 1u << extract->args[3];
    }
    check(axes == 3, "PsParamGen adds both original window offsets in translated SPIR-V");
  }
  std::cout << (checks - failures) << '/' << checks << " checks passed\n";
  return failures ? 1 : 0;
}
