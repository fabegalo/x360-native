#include "../quality/settings.h"
#include "vulkan_core.h"
#include "../memory/guest_buffer_blocks.h"
#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>

#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ShaderLang.h>
#include <algorithm>
#include <bit>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include "../../supervisor/fs_io.h"

#if defined(X360N_NATIVE_D3D12)

#else

#endif

namespace x360n::native {
VulkanPerformance& NativeVulkanPerformance() {
  thread_local VulkanPerformance counters{GetNativeSettings().vulkan_perf.Get()};
  return counters;
}
void CheckVulkan(VkResult result, const char* operation) {
  if (result != VK_SUCCESS)
    throw std::runtime_error(std::string("Native Vulkan: ") + operation +
                             " VkResult=" + std::to_string(int(result)));
}

struct VulkanBuffer::Sparse {
  GuestBufferBlocks<VkDeviceMemory> memory;
  std::array<VkSparseMemoryBind, decltype(memory)::kCount> pending;
  uint32_t count = 0, type = 0;
};

VulkanBuffer::VulkanBuffer(const rex::gpu::vulkan::VulkanDevice& device,
                           VkDeviceSize size, VkBufferUsageFlags usage, Access access)
    : device_(device), size_(size) {
  if (!size) throw std::invalid_argument("Native Vulkan: zero buffer size");
  const auto& fn = device_.GetFunctions();
  const auto vk = device_.GetDevice();
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size = size;
  info.usage = usage;
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (access == Access::kGuest) {
    if (size != GuestMemoryMirror::kSize) throw std::invalid_argument("Native: invalid guest buffer size");
    const auto& features = device_.GetProperties();
    if (GetNativeSettings().sparse_memory.Get() && features.sparseBinding &&
        features.sparseResidencyBuffer && device_.GetQueueFamilySparseBinding() != UINT32_MAX) {
      VkPhysicalDeviceProperties props{};
      device_.GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceProperties(device_.GetPhysicalDevice(), &props);
      if (props.sparseProperties.residencyNonResidentStrict && props.limits.sparseAddressSpaceSize >= size) {
        auto sparse = std::make_unique<Sparse>();
        info.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
        VkBuffer candidate;
        const auto result = fn.vkCreateBuffer(vk, &info, nullptr, &candidate);
        if (result == VK_SUCCESS) {
          VkMemoryRequirements req{};
          fn.vkGetBufferMemoryRequirements(vk, candidate, &req);
          const auto local = req.memoryTypeBits & device_.GetMemoryTypes().device_local;
          if (local && GuestBufferBlocks<VkDeviceMemory>::kBytes % req.alignment == 0) {
            sparse->type = std::countr_zero(local);
            sparse_ = std::move(sparse);
            buffer_ = candidate;
            measured_ = NativeVulkanPerformance().enabled;
            if (measured_) ++NativeVulkanPerformance().buffers;
            REXLOG_INFO("Native Vulkan guest memory: on demand");
            return;
          }
          fn.vkDestroyBuffer(vk, candidate, nullptr);
        } else {
          REXLOG_WARN("Native Vulkan: guest buffer reservation failed VkResult={}", int(result));
        }
        info.flags = 0;
      }
    }
    access = Access::kDevice;
    REXLOG_INFO("Native Vulkan guest memory: committed");
  }
  CheckVulkan(fn.vkCreateBuffer(vk, &info, nullptr, &buffer_), "create buffer");
  try {
    VkMemoryRequirements requirements{};
    fn.vkGetBufferMemoryRequirements(vk, buffer_, &requirements);
    const auto& types = device_.GetMemoryTypes();
    uint32_t allowed = requirements.memoryTypeBits;
    uint32_t preferred;
    if (access == Access::kDevice) {
      preferred = allowed & types.device_local;
    } else {
      allowed &= types.host_visible;
      preferred = allowed & (access == Access::kReadback ? types.host_cached : types.host_coherent);
    }
    if (!allowed) throw std::runtime_error("Native Vulkan: no compatible buffer memory type");
    const uint32_t type = std::countr_zero(preferred ? preferred : allowed);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    CheckVulkan(fn.vkAllocateMemory(vk, &allocate, nullptr, &memory_), "allocate buffer memory");
    allocation_size_ = requirements.size;
    CheckVulkan(fn.vkBindBufferMemory(vk, buffer_, memory_, 0), "bind buffer memory");
    coherent_ = (types.host_coherent & (uint32_t(1) << type)) != 0;
    if (access != Access::kDevice) {
      void* mapping = nullptr;
      CheckVulkan(fn.vkMapMemory(vk, memory_, 0, VK_WHOLE_SIZE, 0, &mapping), "map buffer memory");
      mapped_ = static_cast<std::byte*>(mapping);
    }
    auto& perf = NativeVulkanPerformance();
    if (perf.enabled) {
      measured_ = true;
      ++perf.buffers;
      perf.allocated_bytes += allocation_size_;
      perf.live_bytes += allocation_size_;
      perf.peak_bytes = std::max(perf.peak_bytes, perf.live_bytes);
    }
  } catch (...) {
    fn.vkDestroyBuffer(vk, buffer_, nullptr);
    if (memory_) fn.vkFreeMemory(vk, memory_, nullptr);
    throw;
  }
}

VulkanBuffer::~VulkanBuffer() {
  if (measured_) NativeVulkanPerformance().live_bytes -= allocation_size_;
  const auto& fn = device_.GetFunctions();
  const auto vk = device_.GetDevice();
  if (mapped_) fn.vkUnmapMemory(vk, memory_);
  fn.vkDestroyBuffer(vk, buffer_, nullptr);
  if (memory_) fn.vkFreeMemory(vk, memory_, nullptr);
  if (sparse_) {
    for (auto block : sparse_->memory.blocks)
      if (block) fn.vkFreeMemory(vk, block, nullptr);
  }
}

void VulkanBuffer::EnsureGuestBacking(uint32_t address, uint32_t length) {
  if (!sparse_) return;
  sparse_->memory.Ensure(address, length, [this](uint32_t offset, uint32_t bytes) {
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    info.allocationSize = bytes;
    info.memoryTypeIndex = sparse_->type;
    VkDeviceMemory block;
    CheckVulkan(device_.GetFunctions().vkAllocateMemory(device_.GetDevice(), &info, nullptr, &block),
                "allocate guest block");
    sparse_->pending[sparse_->count++] = {offset, bytes, block, 0, 0};
    allocation_size_ += bytes;
    if (measured_) {
      auto& perf = NativeVulkanPerformance();
      perf.allocated_bytes += bytes;
      perf.live_bytes += bytes;
      perf.peak_bytes = std::max(perf.peak_bytes, perf.live_bytes);
    }
    return block;
  });
}

bool VulkanBuffer::BindPending(VkSemaphore& ready) {
  if (!sparse_ || !sparse_->count) return false;
  const auto& fn = device_.GetFunctions();
  if (!ready) {
    VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    CheckVulkan(fn.vkCreateSemaphore(device_.GetDevice(), &info, nullptr, &ready), "create guest binding semaphore");
  }
  // Bind only previously untouched ranges. A sparse bind is not implicitly
  // ordered with command execution, even on the same queue.
  VkSparseBufferMemoryBindInfo ranges{buffer_, sparse_->count, sparse_->pending.data()};
  VkBindSparseInfo bind{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
  bind.bufferBindCount = 1;
  bind.pBufferBinds = &ranges;
  bind.signalSemaphoreCount = 1;
  bind.pSignalSemaphores = &ready;
  auto queue = device_.AcquireQueue(device_.GetQueueFamilySparseBinding(), 0);
  CheckVulkan(fn.vkQueueBindSparse(queue.GetQueue(), 1, &bind, VK_NULL_HANDLE), "bind guest blocks");
  sparse_->count = 0;
  return true;
}

void VulkanBuffer::SynchronizeMapping(VkDeviceSize offset, VkDeviceSize size, bool invalidate) {
  if (!mapped_ || offset > size_ || size > size_ - offset)
    throw std::out_of_range("Native Vulkan: mapped buffer range is invalid");
  if (!size || coherent_) return;
  const auto atom = device_.GetProperties().nonCoherentAtomSize;
  const auto begin = offset - offset % atom;
  const auto end = std::min(allocation_size_, ((offset + size - 1) / atom + 1) * atom);
  VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory = memory_;
  range.offset = begin;
  range.size = end - begin;
  const auto& fn = device_.GetFunctions();
  CheckVulkan(invalidate ? fn.vkInvalidateMappedMemoryRanges(device_.GetDevice(), 1, &range)
                          : fn.vkFlushMappedMemoryRanges(device_.GetDevice(), 1, &range),
              invalidate ? "invalidate buffer mapping" : "flush buffer mapping");
}
void VulkanBuffer::Flush(VkDeviceSize offset, VkDeviceSize size) {
  SynchronizeMapping(offset, size, false);
}
void VulkanBuffer::Invalidate(VkDeviceSize offset, VkDeviceSize size) {
  SynchronizeMapping(offset, size, true);
}

VulkanSubmissionRing::VulkanSubmissionRing(const rex::gpu::vulkan::VulkanDevice& device)
    : device_(device) {
  const auto& fn = device_.GetFunctions();
  const auto vk = device_.GetDevice();
  try {
    if (NativeVulkanPerformance().enabled) {
      VkPhysicalDeviceProperties properties;
      device_.GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceProperties(device_.GetPhysicalDevice(), &properties);
      timestamp_period_ = properties.limits.timestampPeriod;
      uint32_t count = 0;
      const auto get_families = device_.GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceQueueFamilyProperties;
      get_families(device_.GetPhysicalDevice(), &count, nullptr);
      std::vector<VkQueueFamilyProperties> families(count);
      get_families(device_.GetPhysicalDevice(), &count, families.data());
      timestamp_bits_ = families.at(device_.GetQueueFamilyGraphicsCompute()).timestampValidBits;
      if (timestamp_bits_) {
        VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        query.queryType = VK_QUERY_TYPE_TIMESTAMP;
        query.queryCount = uint32_t(kSlots * 2);
        CheckVulkan(LoadNativeVulkanFunction<PFN_vkCreateQueryPool>(device_, "vkCreateQueryPool")(
            vk, &query, nullptr, &timestamps_), "create performance timestamps");
      }
    }
    for (auto& slot : slots_) {
      VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
      pool.queueFamilyIndex = device_.GetQueueFamilyGraphicsCompute();
      CheckVulkan(fn.vkCreateCommandPool(vk, &pool, nullptr, &slot.pool), "create command pool");
      VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      allocate.commandPool = slot.pool;
      allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      allocate.commandBufferCount = 1;
      CheckVulkan(fn.vkAllocateCommandBuffers(vk, &allocate, &slot.commands), "allocate command buffer");
      VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      CheckVulkan(fn.vkCreateFence(vk, &fence, nullptr, &slot.fence), "create submission fence");
    }
  } catch (...) { Destroy(); throw; }
}
VulkanSubmissionRing::~VulkanSubmissionRing() {
  // A timeout is a backend failure, not permission to free live GPU resources.
  try { Drain(); } catch (const std::exception& error) {
    REX_FATAL("Native Vulkan: unsafe submission teardown: {}", error.what());
  }
  Destroy();
}
void VulkanSubmissionRing::Destroy() {
  const auto& fn = device_.GetFunctions();
  if (timestamps_) LoadNativeVulkanFunction<PFN_vkDestroyQueryPool>(device_, "vkDestroyQueryPool")(
      device_.GetDevice(), timestamps_, nullptr);
  timestamps_ = VK_NULL_HANDLE;
  for (auto& slot : slots_) {
    slot.retained.clear();
    if (slot.pool) fn.vkDestroyCommandPool(device_.GetDevice(), slot.pool, nullptr);
    if (slot.fence) fn.vkDestroyFence(device_.GetDevice(), slot.fence, nullptr);
    if (slot.backing_ready) fn.vkDestroySemaphore(device_.GetDevice(), slot.backing_ready, nullptr);
    slot.backing_ready = VK_NULL_HANDLE;
    slot.pool = VK_NULL_HANDLE;
    slot.fence = VK_NULL_HANDLE;
  }
}
VkCommandBuffer VulkanSubmissionRing::Begin() {
  if (recording_) throw std::logic_error("Native Vulkan: submission is already recording");
  auto& slot = slots_[current_slot()];
  Wait(slot.serial);
  slot.retained.clear();
  const auto& fn = device_.GetFunctions();
  CheckVulkan(fn.vkResetCommandPool(device_.GetDevice(), slot.pool, 0), "reset command pool");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  CheckVulkan(fn.vkBeginCommandBuffer(slot.commands, &begin), "begin command buffer");
  if (timestamps_) {
    const auto query = uint32_t(current_slot() * 2);
    LoadNativeVulkanFunction<PFN_vkCmdResetQueryPool>(device_, "vkCmdResetQueryPool")(slot.commands, timestamps_, query, 2);
    LoadNativeVulkanFunction<PFN_vkCmdWriteTimestamp>(device_, "vkCmdWriteTimestamp")(
        slot.commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timestamps_, query);
  }
  recording_ = true;
  return slot.commands;
}
void VulkanSubmissionRing::RetainResource(std::shared_ptr<void> resource) {
  if (!recording_) throw std::logic_error("Native Vulkan: retaining resource without recording");
  slots_[current_slot()].retained.push_back(std::move(resource));
}
uint64_t VulkanSubmissionRing::Submit(VulkanBuffer* guest) {
  auto& perf = NativeVulkanPerformance();
  VulkanPerformanceTimer timer(perf.submit_ns);
  if (!recording_) throw std::logic_error("Native Vulkan: no command buffer to submit");
  if (serial_ == std::numeric_limits<uint64_t>::max())
    throw std::overflow_error("Native Vulkan: submission serial overflow");
  auto& slot = slots_[current_slot()];
  const auto& fn = device_.GetFunctions();
  if (timestamps_) LoadNativeVulkanFunction<PFN_vkCmdWriteTimestamp>(device_, "vkCmdWriteTimestamp")(
      slot.commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps_, uint32_t(current_slot() * 2 + 1));
  CheckVulkan(fn.vkEndCommandBuffer(slot.commands), "end command buffer");
  CheckVulkan(fn.vkResetFences(device_.GetDevice(), 1, &slot.fence), "reset submission fence");
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &slot.commands;
  // Begin waited for this slot's previous submission to consume its semaphore.
  const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  if (guest && guest->BindPending(slot.backing_ready)) {
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &slot.backing_ready;
    submit.pWaitDstStageMask = &stages;
  }
  VkResult result;
  {
    // Presenter uses queue 0 too. The provider owns its external-synchronization
    // lock so Native submissions cannot race window painting or capture.
    auto queue = device_.AcquireQueue(device_.GetQueueFamilyGraphicsCompute(), 0);
    result = fn.vkQueueSubmit(queue.GetQueue(), 1, &submit, slot.fence);
  }
  if (result != VK_SUCCESS && submit.waitSemaphoreCount) {
    // No graphics fence will cover the already queued bind during teardown.
    auto queue = device_.AcquireQueue(device_.GetQueueFamilySparseBinding(), 0);
    CheckVulkan(fn.vkQueueWaitIdle(queue.GetQueue()), "drain guest bindings after failed submission");
  }
  CheckVulkan(result, "submit queue");
  recording_ = false;
  slot.serial = ++serial_;
  slot.timed = timestamps_ != VK_NULL_HANDLE;
  if (perf.enabled) ++perf.submissions;
  return serial_;
}
void VulkanSubmissionRing::Wait(uint64_t serial) {
  if (serial <= completed_) return;
  if (serial > serial_) throw std::out_of_range("Native Vulkan: waiting for an unsubmitted serial");
  auto& slot = slots_[size_t((serial - 1) % kSlots)];
  // A slot cannot be overwritten without waiting for its old serial.
  if (slot.serial != serial) throw std::logic_error("Native Vulkan: missing submission fence");
  auto& perf = NativeVulkanPerformance();
  VulkanPerformanceTimer timer(perf.wait_ns);
  if (perf.enabled) {
    ++perf.waits;
    const auto status = device_.GetFunctions().vkGetFenceStatus(device_.GetDevice(), slot.fence);
    if (status == VK_NOT_READY) ++perf.blocked_waits;
    else CheckVulkan(status, "measure submission fence");
  }
  const uint32_t limit_ms = std::max(1000u, GetNativeSettings().gpu_timeout_ms.Get());
  const auto result = device_.GetFunctions().vkWaitForFences(
      device_.GetDevice(), 1, &slot.fence, VK_TRUE, uint64_t(limit_ms) * 1'000'000);
  if (result != VK_SUCCESS) {
    const auto operation = "GPU fence (" + std::to_string(limit_ms) + " ms limit)";
    CheckVulkan(result, operation.c_str());
  }
  completed_ = serial;
  MeasureCompleted();
}
void VulkanSubmissionRing::MeasureCompleted() {
  if (!timestamps_) return;
  auto& perf = NativeVulkanPerformance();
  for (size_t i = 0; i < kSlots; ++i) {
    auto& slot = slots_[i];
    if (!slot.timed || !slot.serial || slot.serial > completed_) continue;
    uint64_t ticks[2];
    CheckVulkan(LoadNativeVulkanFunction<PFN_vkGetQueryPoolResults>(device_, "vkGetQueryPoolResults")(
        device_.GetDevice(), timestamps_, uint32_t(i * 2), 2, sizeof(ticks), ticks, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT),
        "read performance timestamps");
    const uint64_t mask = timestamp_bits_ == 64 ? UINT64_MAX : (uint64_t(1) << timestamp_bits_) - 1;
    perf.gpu_ns += uint64_t(double((ticks[1] - ticks[0]) & mask) * timestamp_period_);
    ++perf.gpu_samples;
    slot.timed = false;
  }
}
void VulkanSubmissionRing::Poll() {
  for (uint64_t serial = serial_; serial > completed_; --serial) {
    const auto& slot = slots_[size_t((serial - 1) % kSlots)];
    const auto status = device_.GetFunctions().vkGetFenceStatus(device_.GetDevice(), slot.fence);
    if (status == VK_NOT_READY) continue;
    CheckVulkan(status, "poll submission fence");
    completed_ = serial;
    MeasureCompleted();
    break;
  }
}
void VulkanSubmissionRing::Drain() {
  if (NativeVulkanPerformance().enabled) ++NativeVulkanPerformance().drains;
  Wait(serial_);
}

std::vector<uint32_t> CompileNativeGlsl(VkShaderStageFlagBits stage, std::string_view source) {
  EShLanguage language;
  switch (stage) {
    case VK_SHADER_STAGE_VERTEX_BIT: language = EShLangVertex; break;
    case VK_SHADER_STAGE_FRAGMENT_BIT: language = EShLangFragment; break;
    case VK_SHADER_STAGE_COMPUTE_BIT: language = EShLangCompute; break;
    case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: language = EShLangTessControl; break;
    case VK_SHADER_STAGE_GEOMETRY_BIT: language = EShLangGeometry; break;
    default: throw std::invalid_argument("Native Vulkan: unsupported host shader stage");
  }
  if (source.empty() || source.size() > size_t(std::numeric_limits<int>::max()))
    throw std::invalid_argument("Native Vulkan: invalid host shader source length");
  static std::once_flag initialized;
  std::call_once(initialized, [] {
    if (!glslang::InitializeProcess()) throw std::runtime_error("Native Vulkan: initialize glslang failed");
  });
  // Native host stages use GLSL; guest shaders use the shared translator.
  // Set explicit portable
  // resource limits instead of depending on an optional glslang executable.
  TBuiltInResource limits{};
  limits.maxVertexAttribs = 16;
  limits.maxVertexUniformComponents = limits.maxFragmentUniformComponents = 1024;
  limits.maxVertexOutputVectors = limits.maxFragmentInputVectors = 16;
  limits.maxVaryingFloats = limits.maxVaryingComponents = 64;
  limits.maxVertexOutputComponents = limits.maxFragmentInputComponents = 64;
  limits.maxGeometryInputComponents = limits.maxGeometryOutputComponents = 128;
  limits.maxGeometryOutputVertices = 256;
  limits.maxGeometryTotalOutputComponents = 1024;
  limits.maxGeometryUniformComponents = 1024;
  limits.maxClipDistances = limits.maxCullDistances = limits.maxCombinedClipAndCullDistances = 8;
  limits.maxPatchVertices = 32;
  limits.maxTessGenLevel = 64;
  limits.maxTessControlInputComponents = limits.maxTessControlOutputComponents = 128;
  limits.maxTessControlTotalOutputComponents = 4096;
  limits.maxTessPatchComponents = 120;
  limits.maxTessControlUniformComponents = 1024;
  limits.maxDrawBuffers = 8;
  limits.maxTextureImageUnits = limits.maxCombinedTextureImageUnits = 16;
  limits.maxImageUnits = limits.maxFragmentImageUniforms = limits.maxComputeImageUniforms = 8;
  limits.maxCombinedImageUniforms = limits.maxCombinedShaderOutputResources = 8;
  limits.maxComputeWorkGroupCountX = limits.maxComputeWorkGroupCountY = limits.maxComputeWorkGroupCountZ = 65535;
  limits.maxComputeWorkGroupSizeX = limits.maxComputeWorkGroupSizeY = 1024;
  limits.maxComputeWorkGroupSizeZ = 64;
  limits.maxComputeUniformComponents = 1024;
  limits.maxComputeTextureImageUnits = 16;
  limits.limits = {true, true, true, true, true, true, true, true, true};
  glslang::TShader shader(language);
  const char* text = source.data();
  const int length = int(source.size());
  shader.setStringsWithLengths(&text, &length, 1);
  shader.setEnvInput(glslang::EShSourceGlsl, language, glslang::EShClientVulkan, 450);
  shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
  shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
  constexpr auto messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
  if (!shader.parse(&limits, 450, false, messages))
    throw std::runtime_error(std::string("Native Vulkan: host shader parse failed: ") + shader.getInfoLog());
  glslang::TProgram program;
  program.addShader(&shader);
  if (!program.link(messages))
    throw std::runtime_error(std::string("Native Vulkan: host shader link failed: ") + program.getInfoLog());
  const auto* intermediate = program.getIntermediate(language);
  if (!intermediate) throw std::runtime_error("Native Vulkan: missing host shader intermediate");
  glslang::SpvOptions options{};
  options.disableOptimizer = true;
  std::vector<uint32_t> spirv;
  glslang::GlslangToSpv(*intermediate, spirv, &options);
  if (spirv.empty()) throw std::runtime_error("Native Vulkan: empty host shader SPIR-V");
  return spirv;
}
VkShaderModule CreateNativeShaderModule(const rex::gpu::vulkan::VulkanDevice& device,
                                        std::span<const uint32_t> spirv) {
  if (spirv.size() < 5 || spirv[0] != 0x07230203u)
    throw std::invalid_argument("Native Vulkan: invalid SPIR-V module");
  const auto dump_setting = REX_SETTINGS().Find("gpu.xenos.dump_shaders");
  const auto dump_directory = dump_setting ? (*dump_setting)->GetText() : std::string{};
  uint64_t diagnostic_id = 0;
  if (!dump_directory.empty()) {
    static std::atomic<uint64_t> sequence{0};
    diagnostic_id = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    const auto directory = std::filesystem::path(dump_directory);
    x360n::io::create_directories(directory);
    const auto path = directory / ("native-module-" + std::to_string(diagnostic_id) + ".spv");
    x360n::io::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(spirv.data()), spirv.size_bytes());
    out.close();
    if (!out) throw std::runtime_error("Native Vulkan: could not write requested shader diagnostic");
    REXLOG_INFO("Native Vulkan module begin id={} words={} path={}", diagnostic_id, spirv.size(), path.string());
  }
  VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  info.codeSize = spirv.size_bytes();
  info.pCode = spirv.data();
  VkShaderModule result = VK_NULL_HANDLE;
  CheckVulkan(device.GetFunctions().vkCreateShaderModule(device.GetDevice(), &info, nullptr, &result),
              "create shader module");
  if (diagnostic_id) REXLOG_INFO("Native Vulkan module end id={} module={:016X}", diagnostic_id, uint64_t(result));
  return result;
}
}
